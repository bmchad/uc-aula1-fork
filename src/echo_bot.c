/*
 * Etapa 1: echo bot (seção 3 do README), na placa B.
 *
 * Baseado no exemplo oficial samples/drivers/uart/echo_bot do Zephyr 4.5:
 * a interrupção de recepção junta os caracteres numa linha e, no Enter, põe
 * a linha numa fila de mensagens; a thread principal tira cada linha da fila
 * e responde "Echo: <linha>". Diferenças em relação ao exemplo:
 *
 * - conversa pela UART1 (alias uart-enlace), o fio até a placa A, e não pelo
 *   console; o PC fala com o echo bot pela ponte da placa A;
 * - avisa as perdas que o exemplo descarta em silêncio: os caracteres além
 *   dos 31 de uma linha e as linhas que chegam com a fila cheia;
 * - um Enter com a linha vazia é ignorado. No exemplo, ele vira o primeiro
 *   caractere da linha seguinte: o '\n' de um "\r\n" entrava no próximo eco;
 * - LEDs de evidência (lib/led_status): o verde pisca a cada eco, e o
 *   vermelho acende quando uma linha é truncada ou perdida.
 *
 * ---------------------------------------------------------------------------
 * ROTEIRO DA EXPLICAÇÃO
 *
 * O programa tem dois trabalhadores, como num restaurante:
 * - o garçom é a interrupção (serial_cb, seção 5): é chamado a cada byte
 *   que chega, anota e volta logo, porque o próximo byte pode chegar em
 *   87 µs (115200 bps);
 * - o cozinheiro é a thread principal (main, seção 7): tira as linhas
 *   prontas da fila e responde com calma.
 * Entre os dois fica a fila de mensagens (seção 3), o "quadro de pedidos".
 *
 *   Seção 1  Ferramentas (#include)
 *   Seção 2  Apelidos e a ficha de uma linha
 *   Seção 3  A fila de linhas
 *   Seção 4  A UART e a memória do garçom
 *   Seção 5  serial_cb: o garçom
 *   Seção 6  print_uart: envia um texto pelo fio
 *   Seção 7  main: o cozinheiro
 *
 * ---------------------------------------------------------------------------
 * GLOSSÁRIO DE C (vale também para ponte.c e async_api.c)
 *
 * - #include <x.h>: traz ferramentas prontas de outro arquivo.
 * - #define NOME valor: um apelido; antes de compilar, NOME vira valor.
 * - Tipos: int (inteiro), uint8_t (um byte, de 0 a 255), uint16_t (de 0 a
 *   65535), bool (verdadeiro ou falso), char (um caractere).
 * - char texto[32]: um vetor de 32 caixinhas, numeradas de 0 a 31.
 * - Texto em C termina com '\0', o caractere zero: é assim que o programa
 *   sabe onde ele acaba. 32 caixinhas guardam 31 letras e o '\0'.
 * - struct: uma ficha com vários campos.
 * - Ponteiro: "tipo *p" guarda um endereço de memória; "&x" é o endereço
 *   de x; "p->campo" lê um campo da ficha para onde p aponta.
 * - static (fora de uma função): a variável vive o programa inteiro, e só
 *   este arquivo a enxerga. const: não muda. volatile: pode mudar "por
 *   fora", então o compilador a lê e a grava sempre na memória.
 * - Retornos do Zephyr: 0 é sucesso; um número negativo é erro.
 * - Interrupção: função que o hardware chama na hora de um evento. Tem de
 *   ser rápida e nunca pode esperar; por isso usa K_NO_WAIT.
 * - DT_ALIAS(uart_enlace): o apelido uart-enlace do devicetree (o overlay
 *   boards/frdm_kl25z.overlay), que é a UART1. DEVICE_DT_GET dá o endereço
 *   do objeto que representa essa UART no programa.
 * - K_..._DEFINE: cria um objeto do Zephyr (uma fila, por exemplo) já na
 *   compilação.
 */

/*
 * ===========================================================================
 * SEÇÃO 1 – Ferramentas
 *
 * stdio.h: snprintf, que monta textos (os avisos da seção 7).
 * string.h: strlen, que mede textos (seção 6).
 * zephyr/...: a UART, a fila, os contadores atômicos e o printk.
 * led_status.h: a nossa biblioteca dos LEDs (lib/led_status).
 * ===========================================================================
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/printk.h>

#include <led_status.h>

/*
 * ===========================================================================
 * SEÇÃO 2 – Apelidos e a ficha de uma linha
 *
 * UART_DEVICE_NODE é a UART1, o fio até a placa A (declarada em
 * boards/frdm_kl25z.overlay). MSG_SIZE é o tamanho de uma linha: 31 letras
 * e o '\0'.
 * ===========================================================================
 */
#define UART_DEVICE_NODE DT_ALIAS(uart_enlace)

#define MSG_SIZE 32

/* A ficha de uma linha: as letras e quantas passaram de 31 e se perderam. */
struct linha {
	char texto[MSG_SIZE];
	uint16_t descartados;
};

/*
 * ===========================================================================
 * SEÇÃO 3 – A fila de linhas: o "quadro de pedidos"
 *
 * Cria a fila uart_msgq com 10 lugares, como no exemplo, cada um do tamanho
 * de uma struct linha. O garçom põe as linhas e o cozinheiro as tira. O 4 é
 * o alinhamento na memória que o processador prefere.
 * ===========================================================================
 */
K_MSGQ_DEFINE(uart_msgq, sizeof(struct linha), 10, 4);

/*
 * ===========================================================================
 * SEÇÃO 4 – A UART e a memória do garçom
 * ===========================================================================
 */

/*
 * O endereço do objeto da UART1. Toda função de UART o recebe para saber em
 * qual UART agir.
 */
static const struct device *const uart_dev = DEVICE_DT_GET(UART_DEVICE_NODE);

/* A linha em montagem e quantas letras ela já tem: só o garçom mexe nelas. */
static struct linha rx;
static int rx_buf_pos;

/*
 * Linhas que chegaram com a fila cheia e ainda não foram avisadas. O garçom
 * soma e o cozinheiro lê e zera; atomic_t garante que nenhum dos dois pegue
 * o número pela metade.
 */
static atomic_t linhas_perdidas;

/*
 * ===========================================================================
 * SEÇÃO 5 – serial_cb: o garçom
 *
 * O Zephyr chama esta função a cada interrupção da UART1, ou seja, a cada
 * byte que chega. Ela junta as letras numa linha e, no Enter, põe a linha
 * na fila.
 *
 * Exemplo: o PC manda "oi\r\n".
 *   'o'   vai para texto[0]; a posição passa a 1                 (5.5)
 *   'i'   vai para texto[1]; a posição passa a 2                 (5.5)
 *   '\r'  Enter com a linha preenchida: "oi" vai para a fila,
 *         e a posição volta a 0                                  (5.3)
 *   '\n'  Enter com a linha vazia: ignorado                      (5.4)
 * ===========================================================================
 */
void serial_cb(const struct device *dev, void *user_data)
{
	uint8_t c; /* o byte lido */

	/* Os parâmetros não são usados; isto evita o aviso do compilador. */
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);

	/*
	 * 5.1 Atualiza o estado da UART (o Zephyr exige isso no começo) e sai
	 * se a interrupção não foi por um byte recebido.
	 */
	uart_irq_update(uart_dev);

	if (uart_irq_rx_ready(uart_dev) <= 0) {
		return;
	}

	/*
	 * 5.2 Enquanto conseguir ler 1 byte, trata o byte; "&c" diz onde
	 * guardá-lo. fim_de_linha vale verdadeiro para um Enter ('\n' ou
	 * '\r'); "||" quer dizer "ou".
	 */
	while (uart_fifo_read(uart_dev, &c, 1) == 1) {
		bool fim_de_linha = (c == '\n' || c == '\r');

		if (fim_de_linha && rx_buf_pos > 0) {
			/*
			 * 5.3 Enter com a linha preenchida. Fecha o texto com
			 * '\0'; se letras foram descartadas, acende o vermelho.
			 */
			rx.texto[rx_buf_pos] = '\0';
			if (rx.descartados > 0) {
				led_status_perda();
			}
			/*
			 * Põe a linha na fila sem esperar (K_NO_WAIT). A fila
			 * copia a ficha, então rx pode ser reaproveitada. Um
			 * retorno diferente de 0 é fila cheia: a linha se
			 * perde, é contada e acende o vermelho.
			 */
			if (k_msgq_put(&uart_msgq, &rx, K_NO_WAIT) != 0) {
				atomic_inc(&linhas_perdidas);
				led_status_perda();
			}
			/* Zera tudo para começar a próxima linha. */
			rx_buf_pos = 0;
			rx.descartados = 0;
		} else if (fim_de_linha) {
			/*
			 * 5.4 Enter com a linha vazia, ou o '\n' de um "\r\n":
			 * ignora.
			 */
		} else if (rx_buf_pos < (MSG_SIZE - 1)) {
			/*
			 * 5.5 Letra comum, com espaço: guarda. "rx_buf_pos++"
			 * usa a posição e depois soma 1.
			 */
			rx.texto[rx_buf_pos++] = c;
		} else {
			/* 5.6 Letra comum, sem espaço: só conta a perda. */
			rx.descartados++;
		}
	}
}

/*
 * ===========================================================================
 * SEÇÃO 6 – print_uart: envia um texto pelo fio
 *
 * strlen mede o texto, e o for passa por cada letra. uart_poll_out espera a
 * UART ficar livre e põe a letra no fio. É polling: quem chama fica parado
 * até cada letra sair.
 * ===========================================================================
 */
void print_uart(const char *buf)
{
	int msg_len = strlen(buf);

	for (int i = 0; i < msg_len; i++) {
		uart_poll_out(uart_dev, buf[i]);
	}
}

/*
 * ===========================================================================
 * SEÇÃO 7 – main: o cozinheiro
 *
 * Prepara a UART e os LEDs, liga o garçom, manda a saudação e passa o resto
 * do tempo tirando linhas da fila e respondendo.
 * ===========================================================================
 */
int main(void)
{
	/*
	 * 7.1 tx recebe a linha tirada da fila; aviso é o espaço para montar
	 * os avisos.
	 */
	struct linha tx;
	char aviso[64];

	/*
	 * 7.2 Preparação: confere a UART1, liga os LEDs (se falharem, o eco
	 * segue sem eles) e registra serial_cb como o garçom da UART1. O printk
	 * sai pelo console, o USB da placa B, e não pelo fio.
	 */
	if (!device_is_ready(uart_dev)) {
		printk("echo_bot: a UART1 (uart-enlace) nao esta pronta\n");
		return 0;
	}

	if (led_status_iniciar() != 0) {
		printk("echo_bot: os LEDs nao iniciaram; o eco segue sem eles\n");
	}

	int ret = uart_irq_callback_user_data_set(uart_dev, serial_cb, NULL);

	if (ret < 0) {
		printk("echo_bot: erro ao configurar a interrupcao da UART: %d\n", ret);
		return 0;
	}

	/* 7.3 Liga a recepção: a partir daqui, o garçom trabalha. */
	uart_irq_rx_enable(uart_dev);

	/* 7.4 A saudação, pelo fio. */
	print_uart("Hello! I'm your echo bot.\r\n");
	print_uart("Tell me something and press enter:\r\n");

	/*
	 * 7.5 O coração do programa. k_msgq_get(..., K_FOREVER) tira uma linha
	 * da fila; com a fila vazia, a thread dorme até chegar uma, sem gastar
	 * processador. Para cada linha, responde "Echo: <linha>" e pisca o
	 * verde.
	 */
	while (k_msgq_get(&uart_msgq, &tx, K_FOREVER) == 0) {
		print_uart("Echo: ");
		print_uart(tx.texto);
		print_uart("\r\n");
		led_status_entregue();

		/*
		 * 7.6 Aviso de linha truncada. snprintf monta o texto em aviso
		 * sem passar do tamanho dele: %u vira o número e %s, o texto.
		 * "condição ? a : b" escolhe a se a condição for verdadeira e
		 * b se não for (aqui, singular ou plural).
		 */
		if (tx.descartados > 0) {
			snprintf(aviso, sizeof(aviso),
				 "Aviso: linha truncada, %u %s\r\n", tx.descartados,
				 tx.descartados == 1 ? "caractere descartado"
						     : "caracteres descartados");
			print_uart(aviso);
		}

		/*
		 * 7.7 Aviso de linhas perdidas. atomic_set zera o contador e
		 * devolve o valor antigo de uma vez só. Em dois passos (ler e
		 * depois zerar), uma perda somada pelo garçom entre os dois
		 * sumiria.
		 */
		atomic_val_t perdidas = atomic_set(&linhas_perdidas, 0);

		if (perdidas > 0) {
			snprintf(aviso, sizeof(aviso), "Aviso: %ld %s\r\n", (long)perdidas,
				 perdidas == 1 ? "linha perdida" : "linhas perdidas");
			print_uart(aviso);
		}
	}
	/* Nunca chega aqui: com K_FOREVER, k_msgq_get sempre devolve 0. */
	return 0;
}
