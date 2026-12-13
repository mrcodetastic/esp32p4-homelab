#include "dns_captive.h"

#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

static const char *TAG = "dns_cap";

static volatile bool s_running = false;
static int s_sock = -1;
static uint32_t s_ap_ip_nbo = 0;
static TaskHandle_t s_task = NULL;

typedef struct __attribute__((packed)) {
    uint16_t id;
    uint16_t flags;
    uint16_t qdcount;
    uint16_t ancount;
    uint16_t nscount;
    uint16_t arcount;
} dns_hdr_t;

static void dns_task(void *arg)
{
    (void)arg;
    uint8_t buf[512];
    struct sockaddr_in client_addr;
    socklen_t addr_len;

    ESP_LOGI(TAG, "Captive portal DNS server started on UDP/53");

    while (s_running) {
        addr_len = sizeof(client_addr);
        int len = recvfrom(s_sock, buf, sizeof(buf) - 16, 0,
                           (struct sockaddr *)&client_addr, &addr_len);
        if (len < (int)sizeof(dns_hdr_t)) {
            if (!s_running) {
                break;
            }
            continue;
        }

        dns_hdr_t *hdr = (dns_hdr_t *)buf;
        uint16_t qdcount = ntohs(hdr->qdcount);
        if (qdcount == 0) {
            continue;
        }

        // Skip question section to find end of first query
        int pos = (int)sizeof(dns_hdr_t);
        while (pos < len && buf[pos] != 0) {
            uint8_t label_len = buf[pos];
            if ((label_len & 0xC0) == 0xC0) {
                pos += 2;
                break;
            }
            pos += label_len + 1;
        }
        if (pos < len && buf[pos] == 0) {
            pos++; // NUL terminator
        }
        // QTYPE (2) + QCLASS (2)
        if (pos + 4 > len) {
            continue;
        }
        uint16_t qtype = (uint16_t)((buf[pos] << 8) | buf[pos + 1]);
        pos += 4;

        // Build DNS response
        hdr->flags = htons(0x8180); // Standard query response, recursion available, no error
        hdr->qdcount = htons(1);
        hdr->nscount = 0;
        hdr->arcount = 0;

        if (qtype == 1 || qtype == 255) { // A or ANY
            hdr->ancount = htons(1);
            // Pointer to question name at offset 12 (0xC00C)
            uint8_t ans[16] = {
                0xC0, 0x0C,             // Name pointer
                0x00, 0x01,             // Type A
                0x00, 0x01,             // Class IN
                0x00, 0x00, 0x00, 0x3C, // TTL 60s
                0x00, 0x04,             // RDLENGTH 4
                0, 0, 0, 0              // IPv4
            };
            memcpy(&ans[12], &s_ap_ip_nbo, 4);
            if (pos + (int)sizeof(ans) <= (int)sizeof(buf)) {
                memcpy(buf + pos, ans, sizeof(ans));
                pos += (int)sizeof(ans);
            }
        } else {
            // Return NODATA for AAAA etc. so clients fall back to IPv4 immediately
            hdr->ancount = 0;
        }

        sendto(s_sock, buf, pos, 0, (struct sockaddr *)&client_addr, addr_len);
    }

    if (s_sock >= 0) {
        close(s_sock);
        s_sock = -1;
    }
    s_task = NULL;
    ESP_LOGI(TAG, "Captive portal DNS server stopped");
    vTaskDelete(NULL);
}

esp_err_t dns_captive_start(uint32_t ap_ip_nbo)
{
    s_ap_ip_nbo = ap_ip_nbo;
    if (s_running) {
        return ESP_OK;
    }

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "socket failed");
        return ESP_FAIL;
    }

    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "bind UDP/53 failed");
        close(sock);
        return ESP_FAIL;
    }

    s_sock = sock;
    s_running = true;
    if (xTaskCreate(dns_task, "dns_cap", 4096, NULL, 3, &s_task) != pdPASS) {
        s_running = false;
        close(s_sock);
        s_sock = -1;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void dns_captive_stop(void)
{
    if (!s_running) {
        return;
    }
    s_running = false;
    // Task wakes within 1s timeout and closes socket
}

bool dns_captive_is_running(void)
{
    return s_running;
}
