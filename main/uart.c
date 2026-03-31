#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "esp_log.h"
#include "driver/uart.h"
#include "string.h"
#include "driver/gpio.h"

#include "freertos/ringbuf.h"

#define TXD_PIN (CONFIG_EXAMPLE_UART_TXD)
#define RXD_PIN (CONFIG_EXAMPLE_UART_RXD)

/**
 * using custom implementation for rx buffer to handle non contiguous receive from uart
 * existing ringbuf for tx is okay
 */

#define TX_BUF_SIZE 1024
#define RX_BUF_SIZE 1024

#define RX_BUF_PADDING (RX_BUF_SIZE / 2)

RingbufHandle_t buf_handle;

/**
 * RX_BUF_SIZE usable, but a read/write should be no more than RX_BUF_PADDING
 * when a write goes past RX_BUF_SIZE, start copying to 0
 * when past RX_BUF_SIZE + RX_BUF_PADDING, move write pointer to >0
 * after read, move read pointer back to 0 when past RX_BUF_SIZE
 */
static char uart_buf[RX_BUF_SIZE * 2];
static size_t uart_buf_read = RX_BUF_PADDING;
static size_t uart_buf_write = RX_BUF_PADDING;
static size_t uart_buf_read_remaining = 0;
static size_t uart_buf_write_remaining = RX_BUF_SIZE;

List_t xTasksBufWriteWait;
List_t xTasksBufReadWait;
portMUX_TYPE muxBuf;

void buf_init(void)
{
    vListInitialise(&xTasksBufWriteWait);
    vListInitialise(&xTasksBufReadWait);
    portMUX_INITIALIZE(&muxBuf);
    buf_handle = xRingbufferCreate(TX_BUF_SIZE, RINGBUF_TYPE_NOSPLIT);
    if (buf_handle == NULL) {
        printf("Failed to create ring buffer\n");
    }
}

static char *buf_write_acquire(size_t *remaining)
{
    portENTER_CRITICAL(&muxBuf);
    *remaining = MIN(uart_buf_write_remaining, RX_BUF_PADDING);
    char *ptr = uart_buf + uart_buf_write;
    portEXIT_CRITICAL(&muxBuf);
    return ptr;
}

static void buf_write_finish(size_t wrote)
{
    if (!wrote) {
        return;
    }
    portENTER_CRITICAL(&muxBuf);
    uart_buf_write += wrote;
    uart_buf_read_remaining += wrote;
    uart_buf_write_remaining -= wrote;
    if (uart_buf_write > RX_BUF_SIZE) {
        size_t copy_amt = MIN(uart_buf_write - RX_BUF_SIZE, wrote);
        memcpy(uart_buf + uart_buf_write - RX_BUF_SIZE - copy_amt, uart_buf + uart_buf_write - copy_amt, copy_amt);
    }
    if (uart_buf_write > RX_BUF_SIZE + RX_BUF_PADDING) {
        uart_buf_write -= RX_BUF_SIZE;
    }
    if (listLIST_IS_EMPTY(&xTasksBufReadWait) == pdFALSE) {
        if (xTaskRemoveFromEventList(&xTasksBufReadWait) == pdTRUE) {
            portYIELD_WITHIN_API();
        }
    }
    portEXIT_CRITICAL(&muxBuf);
}

static void buf_read_wait(bool ignore_existing)
{
    portENTER_CRITICAL(&muxBuf);
    if (uart_buf_read_remaining && !ignore_existing) {
        portEXIT_CRITICAL(&muxBuf);
        return;
    }
    vTaskPlaceOnEventList(&xTasksBufReadWait, portMAX_DELAY);
    portYIELD_WITHIN_API();
    portEXIT_CRITICAL(&muxBuf);
}

static char *buf_read_acquire(size_t *remaining)
{
    portENTER_CRITICAL(&muxBuf);
    *remaining = MIN(uart_buf_read_remaining, RX_BUF_PADDING);
    char *ptr = uart_buf + uart_buf_read;
    portEXIT_CRITICAL(&muxBuf);
    return ptr;
}

static void buf_read_finish(size_t read)
{
    if (!read) {
        return;
    }
    portENTER_CRITICAL(&muxBuf);
    uart_buf_read += read;
    uart_buf_read_remaining -= read;
    uart_buf_write_remaining += read;
    if (uart_buf_read > RX_BUF_SIZE) {
        uart_buf_read -= RX_BUF_SIZE;
    }
    portEXIT_CRITICAL(&muxBuf);
}

/**
 * UART
 */
void init(void)
{
    const uart_config_t uart_config = {
        .baud_rate = 1000000,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    // We won't use a buffer for sending data.
    uart_driver_install(UART_NUM_1, RX_BUF_SIZE, 0, 0, NULL, 0);
    uart_param_config(UART_NUM_1, &uart_config);
    uart_set_pin(UART_NUM_1, TXD_PIN, RXD_PIN, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
}

int sendData(const char* logName, const char* data)
{
    const int len = strlen(data);
    const int txBytes = uart_write_bytes(UART_NUM_1, data, len);
    ESP_LOGI(logName, "Wrote %d bytes", txBytes);
    return txBytes;
}

static void uart_write_msg(uint8_t *data, int16_t len)
{
	uint8_t msg[65] = {0};
	int16_t header_len = len / 8;
	uint8_t *buf = msg + 1 + header_len;
	uint64_t *zero_flags = (uint64_t *)(msg + 1);
	uint8_t *zero_flags_buf = msg + 1;

	memcpy(buf, data, len);

	for (int i = 0; i < len; i++)
	{
		if (!*buf)
			*buf = 0x08; // doesn't matter
		else
			*zero_flags |= 1 << i;
		buf++;
	}

	for (int i = 0; i < header_len; i++)
	{
		if (!*zero_flags_buf)
			*zero_flags_buf = 0x08; // doesn't matter
		else
			*msg |= 1 << i;
		zero_flags_buf++;
	}

	*msg |= 1 << header_len; // use as flag for message length

    UBaseType_t res =  xRingbufferSend(buf_handle, msg, strlen((char *)msg) + 1, 0);
    if (res != pdTRUE) {
        printf("Failed to send item\n");
    }
}

static uint8_t *uart_read_msg(uint8_t *msg, int16_t *len)
{
	int16_t msg_len = strlen((char *)msg);
	int16_t header_len = (msg_len - 1) / 9;
	int16_t buf_len = header_len * 8;
	uint8_t *buf = msg + 1 + header_len;
	uint64_t *zero_flags = (uint64_t *)(msg + 1);
	uint8_t *zero_flags_buf = msg + 1;

	if (msg_len != 1 + header_len + buf_len)
		return NULL;

	if (!(*msg & (1 << header_len)) || *msg >= (1 << (header_len + 1)))
		return NULL;

	for (int i = 0; i < header_len; i++)
	{
		if (!(*msg & (1 << i)))
			*zero_flags_buf = 0;
		zero_flags_buf++;
	}

	for (int i = 0; i < buf_len; i++)
	{
		if (!(*zero_flags & (1 << i)))
			*buf = 0;
		buf++;
	}

	*len = buf_len;
	return msg + 1 + header_len;
}

void tx_task(void *arg)
{
    static const char *TX_TASK_TAG = "TX_TASK";
    esp_log_level_set(TX_TASK_TAG, ESP_LOG_INFO);
    while (!buf_handle) {
        vTaskDelay(1);
    }
    while (1) {
        // uart can have tx buf, maybe depend on it?
        size_t len;
        char *data = (char *)xRingbufferReceive(buf_handle, &len, portMAX_DELAY);
    	uart_write_bytes(UART_NUM_1, data, len); // uart uses no-split buf ringbuf
        vRingbufferReturnItem(buf_handle, data);
    }
}

void rx_task(void *arg)
{
    static const char *RX_TASK_TAG = "RX_TASK";
    esp_log_level_set(RX_TASK_TAG, ESP_LOG_WARN);
    while (1) {
        // uart has an rx buf already, maybe depend on it?
        size_t len;
        char *data = buf_write_acquire(&len);
        if (len == 0) {
            ESP_LOGW(RX_TASK_TAG, "Buffer full");
        }
        const int rxBytes = uart_read_bytes(UART_NUM_1, data, len, 0); // uart uses byte buf ringbuf
        if (rxBytes > 0) {
            buf_write_finish(rxBytes);
            ESP_LOGI(RX_TASK_TAG, "Read %d bytes", rxBytes);
        } else {
            vTaskDelay(0);
        }
    }
}

static void packet_roundtrip(void)
{
	uint8_t buf[8] = {0};

	buf[0] = 0x51; // prefix

	uart_write_msg(buf, 8);
}

static void scan_rx(uint8_t *buf, int16_t len)
{
	switch (len)
	{
	case 8:
	    switch (buf[0])
	    {
	    case 0x52: // device list hash
            packet_roundtrip();
//		    printf("Received message: 0x52\n");
            // send packet in response
            // save/check stored tracker and crc
            // save latency response
            break;
	    case 0x53: // device id and address
		    printf("Received message: 0x53\n");
            break;
	    case 0x54: // receiver address
		    printf("Received message: 0x54\n");
            break;
	    default:
		    printf("Unknown message: 0x%02X\n", buf[0]);
	    }
        break;
	case 16: // tracker data
        // parse data and send off for other purposes
        break;
	default:
		printf("Message is wrong length: %d\n", len);
	}
}

void parse_task(void *arg)
{
    static const char *PARSE_TASK_TAG = "PARSE_TASK";
    esp_log_level_set(PARSE_TASK_TAG, ESP_LOG_ERROR);
    while (1) {
        buf_read_wait(false);
        size_t len;
        char *raw = buf_read_acquire(&len);
        ESP_LOGI(PARSE_TASK_TAG, "Received %d bytes from buffer", len);
        ESP_LOG_BUFFER_HEXDUMP(PARSE_TASK_TAG, raw, MIN(len, 64), ESP_LOG_VERBOSE);
        size_t msg_len = strnlen(raw, len);
        if (len == msg_len)
        {
            if (len == RX_BUF_PADDING) // maximum read and no message found
            {
                ESP_LOGE(PARSE_TASK_TAG, "No message in %d bytes", len);
                buf_read_finish(len);
            }
            else
            {
                ESP_LOGW(PARSE_TASK_TAG, "No message in %d bytes", len);
                buf_read_wait(true); // wait for more data, e.g. buffer was too short to contain anything
            }
        }
        else
        {
            ESP_LOGI(PARSE_TASK_TAG, "Seen %d byte message", msg_len);
            ESP_LOG_BUFFER_HEXDUMP(PARSE_TASK_TAG, raw, MIN(msg_len, 64), ESP_LOG_VERBOSE);
            int16_t data_len;
            uint8_t *buf = uart_read_msg((uint8_t *)raw, &data_len);
            if (buf)
                scan_rx(buf, data_len);
			else
				ESP_LOGE(PARSE_TASK_TAG, "Received invalid or corrupted message");
            buf_read_finish(msg_len + 1); // include null terminated character
        }
    }
}
