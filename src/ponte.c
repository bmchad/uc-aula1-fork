/*
 * Ponte da bancada (seção 2.4 do README): liga o PC (UART0, a porta serial
 * USB do DAPLink) ao enlace entre as placas (UART1, PTE0/PTE1).
 *
 * Repassa byte a byte, sem alterar nada, nos dois sentidos:
 *
 *   PC --UART0--> [do_pc]  --UART1--> fio
 *   PC <--UART0-- [do_fio] <--UART1-- fio
 *
 * As duas UARTs trabalham por interrupção. Cada sentido tem um buffer
 * circular: a interrupção de recepção de uma UART põe o byte no buffer e liga
 * a interrupção de transmissão da outra, que tira o byte do buffer e o envia.
 * As duas interrupções têm a mesma prioridade, então uma não interrompe a
 * outra, e cada buffer tem um só produtor e um só consumidor.
 *
 * As UARTs da KL25Z não têm FIFO: cada interrupção trata um byte. As duas
 * andam a 115200 bps, então os bytes saem no ritmo em que chegam, e o buffer
 * só absorve a diferença entre os dois lados.
 *
 * Depois do aviso "ponte: pronta", o firmware não imprime mais nada: o
 * console é a própria UART0, e um printk se misturaria aos bytes repassados.
 *
 * ---------------------------------------------------------------------------
 * ROTEIRO DA EXPLICAÇÃO
 *
 * Aqui só há garçons: as interrupções das duas UARTs fazem todo o trabalho,
 * e a main arruma tudo e termina. Os conceitos de C estão no glossário do
 * topo de echo_bot.c.
 *
 *   Seção 1  Ferramentas e tamanho das filas
 *   Seção 2  As duas filas circulares
 *   Seção 3  Contadores de diagnóstico
 *   Seção 4  A ficha de um lado da ponte
 *   Seção 5  Os dois lados, um espelho do outro
 *   Seção 6  isr: o garçom dos dois lados
 *   Seção 7  main: arruma tudo e termina
 */

/*
 * ===========================================================================
 * SEÇÃO 1 – Ferramentas e tamanho das filas
 *
 * A novidade em relação ao echo bot é ring_buffer.h, a fila circular. Cada
 * fila tem 256 posições.
 * ===========================================================================
 */
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/ring_buffer.h>

#define TAM_BUFFER 256

/*
 * ===========================================================================
 * SEÇÃO 2 – As duas filas circulares
 *
 * Uma fila circular é como um relógio de 256 posições: um ponteiro escreve
 * e outro lê, e os dois voltam ao começo depois da última posição. Se o que
 * escreve alcança o que lê, a fila está cheia.
 * ===========================================================================
 */
RING_BUF_DECLARE(do_pc, TAM_BUFFER);  /* chegou do PC, vai para o fio */
RING_BUF_DECLARE(do_fio, TAM_BUFFER); /* chegou do fio, vai para o PC */

/*
 * ===========================================================================
 * SEÇÃO 3 – Contadores de diagnóstico
 *
 * Ninguém no programa lê estes números: quem lê é o pyocd, de fora, sem
 * parar a placa. São volatile para o compilador sempre gravá-los na memória.
 *
 * As UARTs trabalham em 8N1, sem paridade. A uart_err_check (6.3) também
 * sabe informar erro de paridade, mas, com ela desligada, esse erro não
 * ocorre. Nenhum firmware confere os dados: quem os confere, byte a byte,
 * são os testes do PC.
 * ===========================================================================
 */
static volatile uint32_t bytes_perdidos; /* chegaram com o buffer cheio */
static volatile uint32_t erros_uart0;    /* overrun, ruído ou enquadramento */

/*
 * ===========================================================================
 * SEÇÃO 4 – A ficha de um lado da ponte
 *
 * Cada lado tem a sua UART, a fila onde guarda o que chega por ela, a fila
 * de onde tira o que vai enviar, a outra UART e se deve limpar os erros.
 * ===========================================================================
 */
struct lado {
	const struct device *uart;
	struct ring_buf *entrada;   /* recebe os bytes que chegam por esta UART */
	struct ring_buf *saida;     /* guarda os bytes que esta UART vai enviar */
	const struct device *outra; /* a UART que envia o que chega por esta */
	/*
	 * Só a UART0 (LPSCI) limpa os flags de erro. Nela, um overrun não
	 * limpo trava a recepção, e a limpeza é uma escrita no registrador de
	 * status. Na UART1, o driver limpa os flags lendo o registrador de
	 * dados, o que descartaria um byte recebido; ali a leitura normal de
	 * cada byte já limpa o overrun.
	 */
	bool limpar_erros;
};

/*
 * ===========================================================================
 * SEÇÃO 5 – Os dois lados, um espelho do outro
 *
 *   campo     lado_pc (UART0, USB)   lado_fio (UART1, fio)
 *   entrada   do_pc                  do_fio
 *   saida     do_fio                 do_pc
 *   outra     UART1                  UART0
 *
 * ".campo = valor" preenche a ficha pelo nome do campo, e "&do_pc" é o
 * endereço da fila do_pc. DT_CHOSEN(zephyr_console) é a UART0, o console.
 * ===========================================================================
 */
static struct lado lado_pc = {
	.uart = DEVICE_DT_GET(DT_CHOSEN(zephyr_console)),
	.entrada = &do_pc,
	.saida = &do_fio,
	.outra = DEVICE_DT_GET(DT_ALIAS(uart_enlace)),
	.limpar_erros = true,
};

static struct lado lado_fio = {
	.uart = DEVICE_DT_GET(DT_ALIAS(uart_enlace)),
	.entrada = &do_fio,
	.saida = &do_pc,
	.outra = DEVICE_DT_GET(DT_CHOSEN(zephyr_console)),
	.limpar_erros = false,
};

/*
 * ===========================================================================
 * SEÇÃO 6 – isr: o garçom dos dois lados
 *
 * A mesma função atende as duas UARTs. Caminho de um byte 'x' do PC:
 *   1. A UART0 recebe o 'x'. A interrupção do lado_pc o põe em do_pc e
 *      acorda a transmissão da UART1 (6.4).
 *   2. A UART1 fica livre para enviar. A interrupção do lado_fio tira o 'x'
 *      de do_pc, que é a saída dela, e o põe no fio (6.5).
 * ===========================================================================
 */
static void isr(const struct device *dev, void *user_data)
{
	/*
	 * 6.1 user_data diz de qual lado é esta interrupção: é a ficha
	 * entregue no registro (7.3).
	 */
	struct lado *l = user_data;
	uint8_t byte;

	/*
	 * 6.2 "for (;;)" repete sem fim; o break sai quando não há mais nada
	 * pendente. Assim, um evento que chega durante o atendimento não fica
	 * esquecido.
	 */
	for (;;) {
		uart_irq_update(dev);
		if (uart_irq_is_pending(dev) <= 0) {
			break;
		}

		/* 6.3 Só no lado da UART0: limpa e conta os erros (seção 4). */
		if (l->limpar_erros && uart_err_check(dev) != 0) {
			erros_uart0++;
		}

		/*
		 * 6.4 Chegou byte: põe cada um na fila de entrada (com a fila
		 * cheia, conta a perda) e acorda a transmissão da outra UART.
		 */
		if (uart_irq_rx_ready(dev) > 0) {
			while (uart_fifo_read(dev, &byte, 1) == 1) {
				if (ring_buf_put(l->entrada, &byte, 1) == 0) {
					bytes_perdidos++;
				}
			}
			uart_irq_tx_enable(l->outra);
		}

		/*
		 * 6.5 A UART está livre para enviar: se há byte na fila de
		 * saída, envia um; se não há, desliga a interrupção de envio.
		 * Desligar é essencial: uma UART parada está sempre "livre para
		 * enviar", e a interrupção dispararia sem parar.
		 */
		if (uart_irq_tx_ready(dev) > 0) {
			if (ring_buf_get(l->saida, &byte, 1) == 1) {
				uart_fifo_fill(dev, &byte, 1);
			} else {
				uart_irq_tx_disable(dev);
			}
		}
	}
}

/*
 * ===========================================================================
 * SEÇÃO 7 – main: arruma tudo e termina
 * ===========================================================================
 */
int main(void)
{
	/* 7.1 Confere se as duas UARTs estão prontas. */
	if (!device_is_ready(lado_pc.uart) || !device_is_ready(lado_fio.uart)) {
		printk("ponte: UART nao esta pronta\n");
		return 0;
	}

	/*
	 * 7.2 Descarta o que chegou pelo fio antes da ponte começar. O while
	 * com o corpo vazio só repete a leitura até não sobrar nada.
	 */
	uint8_t lixo;

	while (uart_poll_in(lado_fio.uart, &lixo) == 0) {
	}

	/*
	 * 7.3 Registra a mesma isr nas duas UARTs, cada uma com a ficha do seu
	 * lado.
	 */
	uart_irq_callback_user_data_set(lado_pc.uart, isr, &lado_pc);
	uart_irq_callback_user_data_set(lado_fio.uart, isr, &lado_fio);

	/* 7.4 O último texto do programa: daqui em diante, ele não imprime nada. */
	printk("ponte: pronta\n");

	/* 7.5 Liga a recepção nas duas UARTs. */
	uart_irq_rx_enable(lado_fio.uart);
	uart_irq_rx_enable(lado_pc.uart);

	/*
	 * 7.6 Encerra só a main. As interrupções continuam para sempre, e a
	 * ponte segue repassando bytes.
	 */
	return 0;
}
