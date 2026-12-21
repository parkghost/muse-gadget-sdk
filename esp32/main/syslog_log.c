#include "syslog_log.h"

#include <arpa/inet.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"
#include "log_tee.h"

#if CONFIG_HOMEHUB_SYSLOG

#define SYSLOG_LINE_MAX      512
#define SYSLOG_PKT_MAX       640
#define SYSLOG_RING_BYTES    (16 * 1024)
#define SYSLOG_PRI_INFO      134 /* local0.info */
#define SYSLOG_PRI_WARN      132 /* local0.warning */
#define SYSLOG_PRI_ERR       131 /* local0.err */
#define SYSLOG_PRI_DEBUG     135 /* local0.debug */

static RingbufHandle_t s_rb = NULL;
static StaticRingbuffer_t *s_rb_struct = NULL;
static uint8_t *s_rb_storage = NULL;
static atomic_bool s_started = ATOMIC_VAR_INIT(false);
static atomic_uint_fast32_t s_dropped = ATOMIC_VAR_INIT(0);

static size_t sanitize_line(const char *src, size_t len, char *dst, size_t dst_cap) {
    size_t o = 0;
    for (size_t i = 0; i < len && o + 1 < dst_cap; i++) {
        unsigned char c = (unsigned char)src[i];
        /* Strip ANSI CSI escape sequences like \x1b[0;32m */
        if (c == 0x1b && i + 1 < len && src[i + 1] == '[') {
            i += 2;
            while (i < len) {
                unsigned char e = (unsigned char)src[i];
                if (e >= 0x40 && e <= 0x7e) break;
                i++;
            }
            continue;
        }
        if (c == '\r' || c == '\n') continue;
        if (c < 0x20 && c != '\t') continue;
        dst[o++] = (char)c;
    }
    dst[o] = '\0';
    while (o > 0 && (dst[o - 1] == ' ' || dst[o - 1] == '\t')) {
        dst[--o] = '\0';
    }
    return o;
}

static int line_pri(const char *line) {
    if (!line || !line[0]) return SYSLOG_PRI_INFO;
    switch (line[0]) {
        case 'E': return SYSLOG_PRI_ERR;
        case 'W': return SYSLOG_PRI_WARN;
        case 'D':
        case 'V': return SYSLOG_PRI_DEBUG;
        default:  return SYSLOG_PRI_INFO;
    }
}

static bool has_ip_address(void) {
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!netif) return false;
    esp_netif_ip_info_t ip = {0};
    return esp_netif_get_ip_info(netif, &ip) == ESP_OK && ip.ip.addr != 0;
}

static void syslog_line(const char *text, size_t len, size_t full, uint32_t token) {
    (void)full;
    (void)token;
    if (!s_rb || len == 0) return;
    char clean[SYSLOG_LINE_MAX];
    size_t n = sanitize_line(text, len, clean, sizeof(clean));
    if (n == 0) return;
    /* Non-blocking push: never stall the logging task. */
    if (xRingbufferSend(s_rb, clean, n + 1, 0) != pdTRUE) {
        atomic_fetch_add_explicit(&s_dropped, 1, memory_order_relaxed);
    }
}

static const log_tee_sink_t s_sink = {
    .line_bytes = SYSLOG_LINE_MAX,
    .wanted = NULL,
    .line = syslog_line,
};

static void syslog_task(void *arg) {
    (void)arg;
    const char *host = CONFIG_HOMEHUB_SYSLOG_HOST;
    const int port = CONFIG_HOMEHUB_SYSLOG_PORT;
    const char *hostname = CONFIG_HOMEHUB_SYSLOG_HOSTNAME;

    struct sockaddr_in dest = {0};
    dest.sin_family = AF_INET;
    dest.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &dest.sin_addr) != 1) {
        vTaskDelete(NULL);
        return;
    }

    int sock = -1;
    char pkt[SYSLOG_PKT_MAX];
    static const char *const MONTHS[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };

    while (1) {
        size_t item_size = 0;
        char *item = (char *)xRingbufferReceive(s_rb, &item_size, pdMS_TO_TICKS(500));
        if (!item) continue;

        if (!has_ip_address()) {
            vRingbufferReturnItem(s_rb, item);
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        if (sock < 0) {
            sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
            if (sock < 0) {
                vRingbufferReturnItem(s_rb, item);
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
        }

        time_t now = 0;
        struct tm tm_info = {0};
        time(&now);
        localtime_r(&now, &tm_info);
        int pri = line_pri(item);
        int pkt_len;
        if (now > 1700000000 && tm_info.tm_mon >= 0 && tm_info.tm_mon < 12) {
            pkt_len = snprintf(pkt, sizeof(pkt),
                               "<%d>%s %2d %02d:%02d:%02d %s muse: %s",
                               pri, MONTHS[tm_info.tm_mon], tm_info.tm_mday,
                               tm_info.tm_hour, tm_info.tm_min, tm_info.tm_sec,
                               hostname, item);
        } else {
            pkt_len = snprintf(pkt, sizeof(pkt),
                               "<%d>Jan  1 00:00:00 %s muse: %s",
                               pri, hostname, item);
        }
        vRingbufferReturnItem(s_rb, item);

        if (pkt_len > 0) {
            if ((size_t)pkt_len >= sizeof(pkt)) pkt_len = (int)sizeof(pkt) - 1;
            int sent = sendto(sock, pkt, (size_t)pkt_len, 0,
                              (struct sockaddr *)&dest, sizeof(dest));
            if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != ENOMEM) {
                close(sock);
                sock = -1;
            }
        }
    }
}

bool syslog_log_init(void) {
    if (atomic_load_explicit(&s_started, memory_order_acquire)) return true;
    if (!CONFIG_HOMEHUB_SYSLOG_HOST[0] || CONFIG_HOMEHUB_SYSLOG_PORT <= 0) return false;

    s_rb_storage = heap_caps_malloc(SYSLOG_RING_BYTES,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_rb_struct = heap_caps_malloc(sizeof(StaticRingbuffer_t),
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_rb_storage || !s_rb_struct) {
        free(s_rb_storage);
        free(s_rb_struct);
        s_rb_storage = NULL;
        s_rb_struct = NULL;
        return false;
    }

    s_rb = xRingbufferCreateStatic(SYSLOG_RING_BYTES, RINGBUF_TYPE_NOSPLIT,
                                   s_rb_storage, s_rb_struct);
    if (!s_rb) {
        free(s_rb_storage);
        free(s_rb_struct);
        s_rb_storage = NULL;
        s_rb_struct = NULL;
        return false;
    }

    if (!log_tee_add(&s_sink)) {
        vRingbufferDelete(s_rb);
        s_rb = NULL;
        free(s_rb_storage);
        free(s_rb_struct);
        s_rb_storage = NULL;
        s_rb_struct = NULL;
        return false;
    }

    if (xTaskCreate(syslog_task, "syslog_tx", 4096, NULL, 2, NULL) != pdPASS) {
        atomic_store_explicit(&s_started, true, memory_order_release);
        return false;
    }

    atomic_store_explicit(&s_started, true, memory_order_release);
    return true;
}

#else

bool syslog_log_init(void) {
    return false;
}

#endif
