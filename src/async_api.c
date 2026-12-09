/*
 * Etapa 2: async API (seção 4 do README), na placa B, e também na A no CT7.
 *
 * É o exemplo oficial samples/drivers/uart/async_api do Zephyr 4.5
 * (Copyright (c) 2025 Embeint Inc, Apache-2.0), com estas mudanças:
 *
 * - a API assíncrona é a de lib/uart_assincrona (prefixo uart_assinc_), que
 *   a emula sobre a UART por interrupção: os drivers da KL25Z não a têm;
 * - usa a UART1 (alias uart-enlace), o fio até a outra placa; o log continua
 *   no console (UART0), separado dos pacotes;
 * - a fila de envio é criada com K_FIFO_DEFINE; no exemplo, ela fica sem
 *   iniciar e só funciona porque a memória zerada passa por fila vazia;
 * - o LED verde (lib/led_status) pisca a cada pacote enviado (UART_TX_DONE).
 *
 * ---------------------------------------------------------------------------
 * ROTEIRO DA EXPLICAÇÃO
 *
 * O programa nunca vê um byte sozinho. Ele entrega "caixas" inteiras (um
 * pacote para enviar, um buffer para encher) e recebe avisos de "caixa
 * pronta", os eventos, no uart_callback. Quem trabalha byte a byte é a
 * lib/uart_assincrona, escondida por baixo. Os conceitos de C estão no
 * glossário do topo de echo_bot.c.
 *
 *   Seção 1  Ferramentas
 *   Seção 2  Apelidos de tamanho
 *   Seção 3  O estoque de caixinhas e a fila de envio
 *   Seção 4  Os dois buffers de recepção
 *   Seção 5  A UART e o log
 *   Seção 6  uart_callback: os avisos de "caixa pronta"
 *   Seção 7  main: a preparação
 *   Seção 8  main: o ciclo de 5 s
 */

/*
 * ===========================================================================
 * SEÇÃO 1 – Ferramentas
 *
 * As novidades em relação ao echo bot: net_buf.h (as caixinhas de dados),
 * log.h (o log, com hora e nível), random.h (o sorteio) e uart_assincrona.h
 * (a nossa emulação da API assíncrona).
 * ===========================================================================
 */
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/net_buf.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/random/random.h>

#include <led_status.h>
#include <uart_assincrona.h>

/*
 * ===========================================================================
 * SEÇÃO 2 – Apelidos de tamanho
 *
 * UART_DEVICE_NODE é a UART1, o fio até a outra placa
 * (boards/frdm_kl25z.overlay).
 * ===========================================================================
 */
#define UART_DEVICE_NODE DT_ALIAS(uart_enlace)

#define LOOP_ITER_MAX_TX 4 /* no máximo 4 pacotes por ciclo */
#define MAX_TX_LEN 32      /* cada pacote tem até 32 bytes */
#define RX_CHUNK_LEN 32    /* cada buffer de recepção tem 32 bytes */

/*
 * ===========================================================================
 * SEÇÃO 3 – O estoque de caixinhas e a fila de envio
 *
 * NET_BUF_POOL_DEFINE cria um estoque (pool) de 4 caixinhas de 32 bytes. O
 * programa pega uma emprestada para cada pacote e a devolve quando o envio
 * termina. Quatro é o máximo de pacotes de um ciclo.
 *
 * tx_queue guarda os pacotes que esperam a vez com a UART ocupada, e
 * tx_pending_buffer é o pacote sendo enviado agora: o programa precisa dele
 * para devolver a caixinha no fim.
 * ===========================================================================
 */
NET_BUF_POOL_DEFINE(tx_pool, LOOP_ITER_MAX_TX, MAX_TX_LEN, 0, NULL);

K_FIFO_DEFINE(tx_queue);
struct net_buf *tx_pending_buffer;

/*
 * ===========================================================================
 * SEÇÃO 4 – Os dois buffers de recepção
 *
 * async_rx_buffer[2][32] são dois buffers de 32 bytes, que se revezam.
 * async_rx_buffer_idx diz qual deles será entregue na próxima vez; é
 * volatile porque o callback e a main mexem nele.
 * ===========================================================================
 */
uint8_t async_rx_buffer[2][RX_CHUNK_LEN];
volatile uint8_t async_rx_buffer_idx;

/*
 * ===========================================================================
 * SEÇÃO 5 – A UART e o log
 *
 * LOG_MODULE_REGISTER dá ao log o nome "sample" e mostra só as mensagens de
 * nível INF ou mais grave (INF, WRN, ERR). Daí vem o "<inf> sample:" que o
 * teste lê no console. As mensagens LOG_DBG ficam escondidas.
 * ===========================================================================
 */
static const struct device *const uart_dev = DEVICE_DT_GET(UART_DEVICE_NODE);

LOG_MODULE_REGISTER(sample, LOG_LEVEL_INF);

/*
 * ===========================================================================
 * SEÇÃO 6 – uart_callback: os avisos de "caixa pronta"
 *
 * A lib/uart_assincrona chama esta função a cada evento, muitas vezes de
 * dentro de uma interrupção; por isso nada aqui pode esperar (K_NO_WAIT).
 * O switch funciona como uma série de if: "se o evento for este, faça
 * isto". O break encerra cada caso.
 * ===========================================================================
 */
static void uart_callback(const struct device *dev, struct uart_event *evt, void *user_data)
{
	struct net_buf *buf;
	int rc;

	LOG_DBG("EVENT: %d", evt->type); /* escondida: o nível é INF */

	switch (evt->type) {
	case UART_TX_DONE:
		/*
		 * 6.1 Um pacote terminou de sair: pisca o verde e devolve a
		 * caixinha ao estoque (net_buf_unref).
		 */
		LOG_DBG("TX complete %p", tx_pending_buffer);
		led_status_entregue();

		net_buf_unref(tx_pending_buffer);
		tx_pending_buffer = NULL;

		/*
		 * Se há pacote esperando na fila, começa a enviá-lo ali mesmo
		 * e o marca como sendo enviado; se o envio falhar, devolve a
		 * caixinha.
		 */
		buf = k_fifo_get(&tx_queue, K_NO_WAIT);
		if (buf != NULL) {
			rc = uart_assinc_tx(dev, buf->data, buf->len, 0);
			if (rc != 0) {
				LOG_ERR("TX from ISR failed (%d)", rc);
				net_buf_unref(buf);
			} else {
				tx_pending_buffer = buf;
			}
		}
		break;
	case UART_RX_BUF_REQUEST:
		/*
		 * 6.2 O driver pede o próximo buffer: entrega o da vez e troca
		 * o índice (de 0 para 1, ou de 1 para 0) para os dois se
		 * revezarem. __ASSERT_NO_MSG confere que deu certo; ela só age
		 * com as checagens ligadas na configuração.
		 */
		LOG_DBG("Providing buffer index %d", async_rx_buffer_idx);
		rc = uart_assinc_rx_buf_rsp(dev, async_rx_buffer[async_rx_buffer_idx],
					    sizeof(async_rx_buffer[0]));
		__ASSERT_NO_MSG(rc == 0);
		async_rx_buffer_idx = async_rx_buffer_idx ? 0 : 1;
		break;
	case UART_RX_BUF_RELEASED:
	case UART_RX_DISABLED:
		/* 6.3 Buffer liberado ou RX desligado: nada a fazer. */
		break;
	case UART_RX_RDY:
		/*
		 * 6.4 Chegaram bytes: mostra-os no log em hexadecimal (o RX_RDY
		 * que o teste confere). "buf + offset" é onde os bytes novos
		 * começam dentro do buffer, e len é quantos são. O offset
		 * existe porque um buffer pode ser entregue em pedaços.
		 */
		LOG_HEXDUMP_INF(evt->data.rx.buf + evt->data.rx.offset,
				evt->data.rx.len, "RX_RDY");
		break;
	default:
		/* 6.5 Qualquer outro evento: avisa que não sabe tratar. */
		LOG_WRN("Unhandled event %d", evt->type);
	}
}

/*
 * ===========================================================================
 * SEÇÃO 7 – main: a preparação
 *
 * Liga os LEDs e registra o uart_callback (seção 6) na nossa emulação como
 * quem recebe os eventos. Se o registro falhar, para.
 * ===========================================================================
 */
int main(void)
{
	bool rx_enabled = false; /* o RX começa desligado */
	struct net_buf *tx_buf;
	int loop_counter = 0;
	uint8_t num_tx;
	int tx_len;
	int rc;

	if (led_status_iniciar() != 0) {
		LOG_WRN("LEDs not available");
	}

	rc = uart_assinc_callback_set(uart_dev, uart_callback, (void *)uart_dev);
	if (rc != 0) {
		LOG_ERR("Async UART emulation not available (%d)", rc);
		return 0;
	}

	/*
	 * =======================================================================
	 * SEÇÃO 8 – main: o ciclo de 5 s
	 *
	 * Repete para sempre: sorteia e envia os pacotes (8.1 e 8.2), alterna
	 * o RX (8.3) e dorme 5 s (8.4).
	 * =======================================================================
	 */
	while (1) {
		/*
		 * 8.1 O sorteio. "%" dá o resto da divisão: sys_rand32_get() % 4
		 * vai de 0 a 3, e com o + 1 fica de 1 a 4 pacotes.
		 */
		num_tx = (sys_rand32_get() % LOOP_ITER_MAX_TX) + 1;
		LOG_INF("Loop %d: Sending %d packets", loop_counter, num_tx);
		for (int i = 0; i < num_tx; i++) {
			/*
			 * 8.2 Cada pacote: pega uma caixinha do estoque (com
			 * K_FOREVER, espera se não houver), escreve nela
			 * "Loop N: Packet: i\r\n" e marca os bytes usados.
			 * tailroom é o espaço livre na caixinha.
			 */
			tx_buf = net_buf_alloc(&tx_pool, K_FOREVER);
			tx_len = snprintk(tx_buf->data, net_buf_tailroom(tx_buf),
					  "Loop %d: Packet: %d\r\n", loop_counter, i);
			net_buf_add(tx_buf, tx_len);

			/*
			 * Pede o envio. uart_assinc_tx não espera o envio
			 * acabar: só o começa e volta na hora. 0: começou, então
			 * guarda o pacote como sendo enviado. -EBUSY: a UART está
			 * ocupada com o anterior, então o pacote vai para a fila
			 * e sai no UART_TX_DONE do anterior (6.1).
			 * SYS_FOREVER_US: sem limite de tempo.
			 *
			 * Na prática, só o primeiro pacote sai na hora: um
			 * pacote leva cerca de 1,7 ms no fio, e o for é muito
			 * mais rápido. Os outros vão para a fila e saem em
			 * corrente, um a cada UART_TX_DONE.
			 */
			rc = uart_assinc_tx(uart_dev, tx_buf->data, tx_buf->len, SYS_FOREVER_US);
			if (rc == 0) {
				tx_pending_buffer = tx_buf;
			} else if (rc == -EBUSY) {
				LOG_DBG("Queuing buffer %p", tx_buf);
				k_fifo_put(&tx_queue, tx_buf);
			} else {
				LOG_ERR("Unknown error (%d)", rc);
			}
		}

		/*
		 * 8.3 Alterna o RX. Se estava ligado, desliga. Se estava
		 * desligado, liga entregando o buffer 0 (32 bytes, timeout de
		 * 100 µs). Logo em seguida, a biblioteca pede o próximo buffer
		 * (6.2), por isso o índice começa em 1. "!" quer dizer "não":
		 * rx_enabled = !rx_enabled inverte o estado.
		 */
		if (rx_enabled) {
			uart_assinc_rx_disable(uart_dev);
		} else {
			async_rx_buffer_idx = 1;
			uart_assinc_rx_enable(uart_dev, async_rx_buffer[0], RX_CHUNK_LEN, 100);
		}
		rx_enabled = !rx_enabled;
		LOG_INF("RX is now %s", rx_enabled ? "enabled" : "disabled");

		/* 8.4 Conta o ciclo e dorme 5 s: é o período que o CT3 mediu. */
		loop_counter += 1;

		k_sleep(K_SECONDS(5));
	}
}
