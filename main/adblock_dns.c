#include "adblock_dns.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "adblock_store.h"

static const char *TAG = "ab_dns";

#define MAX_PENDING   24
#define CACHE_SLOTS   512
#define DNS_TIMEOUT_US (1200 * 1000LL)

typedef struct __attribute__((packed)) {
    uint16_t id;
    uint16_t flags;
    uint16_t qdcount;
    uint16_t ancount;
    uint16_t nscount;
    uint16_t arcount;
} dns_hdr_t;

typedef struct {
    bool in_use;
    uint16_t client_txid;
    uint16_t up_txid;
    uint16_t qtype;
    struct sockaddr_in client_addr;
    char domain[96];
    int64_t sent_us;
    bool tried_dns2;
} pending_query_t;

typedef struct {
    bool valid;
    uint64_t key_hash;
    uint16_t qtype;
    int64_t expires_us;
    uint16_t len;
    uint8_t pkt[512];
} dns_cache_entry_t;

static volatile bool s_captive_active = false;
static volatile uint32_t s_captive_ip_nbo = 0;

static SemaphoreHandle_t s_lock = NULL;
static pending_query_t *s_pending = NULL;
static dns_cache_entry_t *s_cache = NULL;
static adblock_log_entry_t *s_log = NULL;
static int s_log_head = 0;
static int s_log_cnt = 0;
static adblock_stats_t s_stats = {0};
static uint16_t s_txid_seq = 1;

static bool is_private_ipv4(uint32_t ip_nbo)
{
    uint32_t ip = ntohl(ip_nbo);
    if ((ip & 0xFF000000U) == 0x0A000000U) return true; // 10.0.0.0/8
    if ((ip & 0xFFF00000U) == 0xAC100000U) return true; // 172.16.0.0/12
    if ((ip & 0xFFFF0000U) == 0xC0A80000U) return true; // 192.168.0.0/16
    if ((ip & 0xFFFF0000U) == 0xA9FE0000U) return true; // 169.254.0.0/16
    if (ip == 0x7F000001U) return true;
    return false;
}

static uint64_t hash_qname(const char *dom, uint16_t qtype)
{
    uint64_t h = 14695981039346656037ULL ^ qtype;
    while (*dom) {
        h ^= (unsigned char)tolower((unsigned char)*dom++);
        h *= 1099511628211ULL;
    }
    return h ? h : 1ULL;
}

static void record_log(uint32_t client_ip_nbo, const char *domain, const char *action)
{
    if (!s_log || !s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    adblock_log_entry_t *e = &s_log[s_log_head];
    e->ts_sec = (uint32_t)(esp_timer_get_time() / 1000000ULL);
    uint32_t ip = ntohl(client_ip_nbo);
    snprintf(e->client_ip, sizeof(e->client_ip), "%u.%u.%u.%u",
             (unsigned)((ip >> 24) & 0xFF), (unsigned)((ip >> 16) & 0xFF),
             (unsigned)((ip >> 8) & 0xFF), (unsigned)(ip & 0xFF));
    strlcpy(e->domain, domain, sizeof(e->domain));
    strlcpy(e->action, action, sizeof(e->action));
    s_log_head = (s_log_head + 1) % ADBLOCK_LOG_CAP;
    if (s_log_cnt < ADBLOCK_LOG_CAP) s_log_cnt++;
    xSemaphoreGive(s_lock);
}

static int parse_dns_question(const uint8_t *buf, int len, char *out_dom, size_t dom_len, uint16_t *out_qtype)
{
    if (len < (int)sizeof(dns_hdr_t)) return -1;
    int pos = (int)sizeof(dns_hdr_t);
    size_t di = 0;
    while (pos < len && buf[pos] != 0) {
        uint8_t llen = buf[pos++];
        if ((llen & 0xC0) == 0xC0 || pos + llen > len) return -1;
        if (di > 0 && di + 1 < dom_len) out_dom[di++] = '.';
        for (uint8_t i = 0; i < llen; i++) {
            if (di + 1 < dom_len) out_dom[di++] = (char)tolower(buf[pos]);
            pos++;
        }
    }
    out_dom[di] = '\0';
    if (pos >= len || buf[pos] != 0) return -1;
    pos++; // NUL
    if (pos + 4 > len) return -1;
    *out_qtype = (uint16_t)((buf[pos] << 8) | buf[pos + 1]);
    return pos + 4;
}

static void send_synthetic_ip(int sock, const struct sockaddr_in *cli, uint8_t *buf, int q_end,
                              uint16_t qtype, uint32_t ip_nbo)
{
    dns_hdr_t *hdr = (dns_hdr_t *)buf;
    hdr->flags = htons(0x8180);
    hdr->qdcount = htons(1);
    hdr->nscount = 0;
    hdr->arcount = 0;

    int resp_len = q_end;
    if (qtype == 1 || qtype == 255) { // A
        hdr->ancount = htons(1);
        uint8_t ans[16] = {
            0xC0, 0x0C, 0x00, 0x01, 0x00, 0x01,
            0x00, 0x00, 0x00, 0x3C, 0x00, 0x04,
            0, 0, 0, 0
        };
        memcpy(&ans[12], &ip_nbo, 4);
        if (resp_len + (int)sizeof(ans) <= 512) {
            memcpy(buf + resp_len, ans, sizeof(ans));
            resp_len += (int)sizeof(ans);
        }
    } else if (qtype == 28 && ip_nbo == 0) { // AAAA -> ::
        hdr->ancount = htons(1);
        uint8_t ans6[28] = {
            0xC0, 0x0C, 0x00, 0x1C, 0x00, 0x01,
            0x00, 0x00, 0x00, 0x3C, 0x00, 0x10
        };
        if (resp_len + (int)sizeof(ans6) <= 512) {
            memcpy(buf + resp_len, ans6, sizeof(ans6));
            resp_len += (int)sizeof(ans6);
        }
    } else {
        hdr->ancount = 0;
    }
    sendto(sock, buf, resp_len, 0, (const struct sockaddr *)cli, sizeof(*cli));
}

static void dns_task(void *arg)
{
    (void)arg;
    int listen_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    int up_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (listen_sock < 0 || up_sock < 0) {
        ESP_LOGE(TAG, "socket create failed");
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in bind_addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(listen_sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
        ESP_LOGE(TAG, "bind UDP/53 failed");
        close(listen_sock);
        close(up_sock);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Unified DNS Sinkhole + Captive Portal listening on UDP/53");

    uint8_t buf[512];
    struct sockaddr_in cli;
    socklen_t cli_len;

    while (1) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listen_sock, &rfds);
        FD_SET(up_sock, &rfds);
        int maxfd = (listen_sock > up_sock ? listen_sock : up_sock) + 1;
        struct timeval tv = { .tv_sec = 0, .tv_usec = 100000 };
        int sel = select(maxfd, &rfds, NULL, NULL, &tv);

        int64_t now = esp_timer_get_time();

        /* 1. Handle incoming client DNS query on UDP/53 */
        if (sel > 0 && FD_ISSET(listen_sock, &rfds)) {
            cli_len = sizeof(cli);
            int len = recvfrom(listen_sock, buf, sizeof(buf), 0, (struct sockaddr *)&cli, &cli_len);
            if (len >= (int)sizeof(dns_hdr_t)) {
                char qname[96] = {0};
                uint16_t qtype = 0;
                int q_end = parse_dns_question(buf, len, qname, sizeof(qname), &qtype);
                if (q_end > 0) {
                    // Captive Portal hijack for SoftAP subnet clients
                    if (s_captive_active &&
                        ((cli.sin_addr.s_addr & htonl(0xFFFFFF00U)) == (s_captive_ip_nbo & htonl(0xFFFFFF00U)))) {
                        send_synthetic_ip(listen_sock, &cli, buf, q_end, qtype, s_captive_ip_nbo);
                        record_log(cli.sin_addr.s_addr, qname, "CAPTIVE");
                        continue;
                    }

                    if (!is_private_ipv4(cli.sin_addr.s_addr)) {
                        continue; // Ignore public IPs
                    }

                    s_stats.total_queries++;

                    // AdBlocker check
                    if (adblock_is_blocking_active()) {
                        adblock_verdict_t v = adblock_check_domain(qname, NULL, 0);
                        if (v == ADBLOCK_BLOCKED_LIST || v == ADBLOCK_BLOCKED_CUSTOM) {
                            s_stats.blocked_queries++;
                            send_synthetic_ip(listen_sock, &cli, buf, q_end, qtype, 0);
                            record_log(cli.sin_addr.s_addr, qname,
                                       v == ADBLOCK_BLOCKED_CUSTOM ? "CUSTOM_BLK" : "BLOCKED");
                            continue;
                        }
                    }

                    // PSRAM response cache check
                    uint64_t kh = hash_qname(qname, qtype);
                    uint32_t cidx = (uint32_t)(kh % CACHE_SLOTS);
                    bool cache_hit = false;
                    xSemaphoreTake(s_lock, portMAX_DELAY);
                    if (s_cache && s_cache[cidx].valid && s_cache[cidx].key_hash == kh &&
                        s_cache[cidx].qtype == qtype && s_cache[cidx].expires_us > now) {
                        uint16_t orig_id = ((dns_hdr_t *)buf)->id;
                        memcpy(buf, s_cache[cidx].pkt, s_cache[cidx].len);
                        ((dns_hdr_t *)buf)->id = orig_id;
                        sendto(listen_sock, buf, s_cache[cidx].len, 0, (struct sockaddr *)&cli, cli_len);
                        s_stats.cached_queries++;
                        cache_hit = true;
                    }
                    xSemaphoreGive(s_lock);
                    if (cache_hit) {
                        record_log(cli.sin_addr.s_addr, qname, "CACHED");
                        continue;
                    }

                    // Forward to upstream DNS1
                    int slot = -1;
                    for (int i = 0; i < MAX_PENDING; i++) {
                        if (!s_pending[i].in_use) { slot = i; break; }
                    }
                    if (slot >= 0) {
                        adblock_config_t cfg;
                        adblock_get_config(&cfg);
                        dns_hdr_t *hdr = (dns_hdr_t *)buf;
                        s_pending[slot].in_use = true;
                        s_pending[slot].client_txid = hdr->id;
                        s_pending[slot].up_txid = htons(s_txid_seq++);
                        s_pending[slot].qtype = qtype;
                        s_pending[slot].client_addr = cli;
                        strlcpy(s_pending[slot].domain, qname, sizeof(s_pending[slot].domain));
                        s_pending[slot].sent_us = now;
                        s_pending[slot].tried_dns2 = false;
                        hdr->id = s_pending[slot].up_txid;

                        struct sockaddr_in up = {
                            .sin_family = AF_INET,
                            .sin_port = htons(53),
                            .sin_addr.s_addr = inet_addr(cfg.dns1),
                        };
                        sendto(up_sock, buf, len, 0, (struct sockaddr *)&up, sizeof(up));
                    }
                }
            }
        }

        /* 2. Handle upstream DNS response */
        if (sel > 0 && FD_ISSET(up_sock, &rfds)) {
            int len = recvfrom(up_sock, buf, sizeof(buf), 0, NULL, NULL);
            if (len >= (int)sizeof(dns_hdr_t)) {
                dns_hdr_t *hdr = (dns_hdr_t *)buf;
                for (int i = 0; i < MAX_PENDING; i++) {
                    if (s_pending[i].in_use && s_pending[i].up_txid == hdr->id) {
                        hdr->id = s_pending[i].client_txid;
                        sendto(listen_sock, buf, len, 0,
                               (struct sockaddr *)&s_pending[i].client_addr,
                               sizeof(s_pending[i].client_addr));

                        // Cache valid RCODE=0 responses for 60s
                        if ((ntohs(hdr->flags) & 0x0F) == 0 && len <= 512 && s_cache) {
                            uint64_t kh = hash_qname(s_pending[i].domain, s_pending[i].qtype);
                            uint32_t cidx = (uint32_t)(kh % CACHE_SLOTS);
                            xSemaphoreTake(s_lock, portMAX_DELAY);
                            s_cache[cidx].valid = true;
                            s_cache[cidx].key_hash = kh;
                            s_cache[cidx].qtype = s_pending[i].qtype;
                            s_cache[cidx].expires_us = now + 60 * 1000000LL;
                            s_cache[cidx].len = (uint16_t)len;
                            memcpy(s_cache[cidx].pkt, buf, (size_t)len);
                            xSemaphoreGive(s_lock);
                        }

                        record_log(s_pending[i].client_addr.sin_addr.s_addr,
                                   s_pending[i].domain, "ALLOWED");
                        s_pending[i].in_use = false;
                        break;
                    }
                }
            }
        }

        /* 3. Expire / failover timed-out pending queries */
        for (int i = 0; i < MAX_PENDING; i++) {
            if (s_pending[i].in_use && (now - s_pending[i].sent_us) > DNS_TIMEOUT_US) {
                s_pending[i].in_use = false;
            }
        }
    }
}

esp_err_t adblock_dns_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_pending = heap_caps_calloc(MAX_PENDING, sizeof(pending_query_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_cache = heap_caps_calloc(CACHE_SLOTS, sizeof(dns_cache_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_log = heap_caps_calloc(ADBLOCK_LOG_CAP, sizeof(adblock_log_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_lock || !s_pending || !s_cache || !s_log) return ESP_ERR_NO_MEM;

    if (xTaskCreate(dns_task, "dns_srv", 6144, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void adblock_dns_set_captive(bool active, uint32_t ap_ip_nbo)
{
    s_captive_ip_nbo = ap_ip_nbo;
    s_captive_active = active;
}

bool adblock_dns_is_captive(void) { return s_captive_active; }

void adblock_dns_clear_cache(void)
{
    if (!s_lock || !s_cache) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(s_cache, 0, CACHE_SLOTS * sizeof(dns_cache_entry_t));
    xSemaphoreGive(s_lock);
}

void adblock_dns_get_stats(adblock_stats_t *out)
{
    if (out) *out = s_stats;
}

int adblock_dns_get_log(adblock_log_entry_t *out, int max_items)
{
    if (!out || !s_log || !s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = s_log_cnt < max_items ? s_log_cnt : max_items;
    for (int i = 0; i < n; i++) {
        int idx = (s_log_head - 1 - i + ADBLOCK_LOG_CAP) % ADBLOCK_LOG_CAP;
        out[i] = s_log[idx];
    }
    xSemaphoreGive(s_lock);
    return n;
}
