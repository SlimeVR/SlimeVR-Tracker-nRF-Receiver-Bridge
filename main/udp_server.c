/* BSD Socket API Example

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/
#include <string.h>
#include <sys/param.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_netif.h"
#include "protocol_examples_common.h"
#include "esp_wifi.h"

#include "lwip/err.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"
#include <lwip/netdb.h>

#ifdef CONFIG_EXAMPLE_SOCKET_IP_INPUT_STDIN
#include "addr_from_stdin.h"
#endif

#define HOST_IP_ADDR "255.255.255.255"

#define PORT CONFIG_EXAMPLE_PORT

static const char *TAG = "example";
static const char *payload;

static uint8_t handshake[] = {
    0,0,0,3, // packet type
    0,0,0,0,0,0,0,0, // packet number (placeholder)
    0,0,0,0, // board
    0,0,0,0, // sensor
    0,0,0,0, // mcu
    0,0,0,0,
    0,0,0,0,
    0,0,0,0,
    0,0,0,9, // protocol version (must be >=9 to not setup a sensor)
    1, // fw name string length (must be non empty for SLIMEVR_RAW network protocol)
    48, // fw name string ("0")
    0,0,0,0,0,0, // mac (placeholder)
//    0, // tracker type
//    0, // vendor name string
//    0, // vendor url string
//    0, // product name string
//    0, // update address string
//    0, // update name string
};

static uint8_t heartbeat[] = {
    0,0,0,0, // packet type
    0,0,0,0,0,0,0,0, // packet number (placeholder)
};

static uint8_t pingpong[] = {
    0,0,0,10, // packet type
    0,0,0,0,0,0,0,0, // packet number (placeholder)
    0,0,0,0, // ping id (placeholder)
};

int64_t packet_number = 0;


void udp_server_task(void *pvParameters)
{
    char rx_buffer[128];
    char addr_str[128];
    char host_ip[] = HOST_IP_ADDR;
    int addr_family = 0;
    int ip_protocol = 0;

    while (1) {
        struct sockaddr_in dest_addr;
        dest_addr.sin_addr.s_addr = inet_addr(HOST_IP_ADDR);
        dest_addr.sin_family = AF_INET;
        dest_addr.sin_port = htons(PORT);
        addr_family = AF_INET;
        ip_protocol = IPPROTO_IP;

        int sock = socket(addr_family, SOCK_DGRAM, ip_protocol);
        if (sock < 0) {
            ESP_LOGE(TAG, "Unable to create socket: errno %d", errno);
            break;
        }

        // Set timeout
        struct timeval timeout;
        timeout.tv_sec = 10;
        timeout.tv_usec = 0;
        setsockopt (sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);

        ESP_LOGI(TAG, "Socket created");

        esp_wifi_get_mac(0, handshake + 41 + handshake[40]);
        bool handshake_sent = false;

        struct sockaddr_storage source_addr; // Large enough for both IPv4 or IPv6
        socklen_t socklen = sizeof(source_addr);

        while (1) {

            int err = 0;
            packet_number++;
            if (!handshake_sent) {
                ESP_LOGI(TAG, "Sending handshake to %s:%d", host_ip, dest_addr.sin_port);
                ESP_LOG_BUFFER_HEXDUMP(TAG, handshake, sizeof(handshake), ESP_LOG_INFO);
                payload = (char *)handshake;
                *(int64_t *)(handshake + 4) = __bswap64(packet_number);
                err = sendto(sock, payload, sizeof(handshake), 0, (struct sockaddr *)&dest_addr, sizeof(dest_addr));
                handshake_sent = true;
            }
            else if (rx_buffer[3] == 10) {
                payload = (char *)pingpong;
                *(int64_t *)(pingpong + 4) = __bswap64(packet_number);
                *(int64_t *)(pingpong + 12) = *(int64_t *)(rx_buffer + 12);
                err = sendto(sock, payload, sizeof(pingpong), 0, (struct sockaddr *)&source_addr, sizeof(source_addr));
                ESP_LOGI(TAG, "Sending pingpong to %s:%d", addr_str, ((struct sockaddr_in *)&source_addr)->sin_port);
                ESP_LOG_BUFFER_HEXDUMP(TAG, pingpong, sizeof(pingpong), ESP_LOG_INFO);
            }
            else {
                ESP_LOGI(TAG, "Sending heartbeat to %s:%d", addr_str, ((struct sockaddr_in *)&source_addr)->sin_port);
                ESP_LOG_BUFFER_HEXDUMP(TAG, heartbeat, sizeof(heartbeat), ESP_LOG_INFO);
                payload = (char *)heartbeat;
                *(int64_t *)(heartbeat + 4) = __bswap64(packet_number);
                err = sendto(sock, payload, sizeof(heartbeat), 0, (struct sockaddr *)&source_addr, sizeof(source_addr));
            }
            if (err < 0) {
                ESP_LOGE(TAG, "Error occurred during sending: errno %d", errno);
                handshake_sent = false;
                continue;
            }

            int len = recvfrom(sock, rx_buffer, sizeof(rx_buffer) - 1, 0, (struct sockaddr *)&source_addr, &socklen);

            // Error occurred during receiving
            if (len < 0) {
                ESP_LOGE(TAG, "recvfrom failed: errno %d", errno);
                continue;
            }
            // Data received
            else {
                // Get the sender's ip address as string
                if (source_addr.ss_family == PF_INET) {
                    inet_ntoa_r(((struct sockaddr_in *)&source_addr)->sin_addr, addr_str, sizeof(addr_str) - 1);
                } else if (source_addr.ss_family == PF_INET6) {
                    inet6_ntoa_r(((struct sockaddr_in6 *)&source_addr)->sin6_addr, addr_str, sizeof(addr_str) - 1);
                }
                ESP_LOGI(TAG, "Received %d bytes from %s", len, addr_str);
                ESP_LOG_BUFFER_HEXDUMP(TAG, rx_buffer, len, ESP_LOG_INFO);
            }

//            vTaskDelay(500 / portTICK_PERIOD_MS);
        }

        if (sock != -1) {
            ESP_LOGE(TAG, "Shutting down socket and restarting...");
            shutdown(sock, 0);
            close(sock);
        }
    }
    vTaskDelete(NULL);
}
