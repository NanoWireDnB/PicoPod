// WLAN AP "Pico-iAP-Debug" (WPA2, 192.168.4.1) and HTTP server on port 80.
// Structure follows pico-examples pico_w/wifi/access_point (BSD-3-Clause).
//
// Routes (all GET):
//   /               status page with actions
//   /status.json    machine readable status
//   /events?n=N     last N events of the current session as text
//   /log.bin        raw log region (decode with tools/plog.py)
//   /marker?text=   event marker            /session        new log session
//   /player?cmd=    play|pause|next|prev    /preset?id=N    select test profile + reboot
//   /reconnect      USB soft reconnect      /reboot, /bootsel
//   /logmode?ram=0|1  flash log on / RAM only + reboot
//   /clear?confirm=YES  erase log region

#include "wifi_diag.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_iface.h"
#include "dhcpserver.h"
#include "eventfmt.h"
#include "iap/iap.h"
#include "log/flashlog.h"
#include "lwip/tcp.h"
#include "pico/cyw43_arch.h"
#include "pico/time.h"
#include "sim/player.h"
#include "usb/usb_dev.h"

#ifndef WIFI_AP_SSID
#define WIFI_AP_SSID "Pico-iAP-Debug"
#endif
#ifndef WIFI_AP_PASSWORD
#error "WIFI_AP_PASSWORD must be provided at build time (see scripts/build.ps1)"
#endif

#define RESP_BUF_SIZE (48 * 1024)

typedef struct {
    struct tcp_pcb *pcb;
    char req[768];
    uint16_t req_len;
    bool responding;
    bool owns_buf;
    char hdr[256];
    uint16_t hdr_len;
    const uint8_t *body;
    uint32_t body_len;
    uint32_t queued;        // bytes of hdr+body handed to tcp_write
    uint32_t acked;
} conn_t;

static bool ap_running;
static dhcp_server_t dhcp;
static char resp_buf[RESP_BUF_SIZE];
static bool resp_buf_busy;

// ---------------------------------------------------------------------------------------
// Response helpers

static int appendf(char *buf, int *w, int size, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static int appendf(char *buf, int *w, int size, const char *fmt, ...) {
    if (*w >= size - 1) return 0;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *w, (size_t)(size - *w), fmt, ap);
    va_end(ap);
    if (n < 0) return 0;
    *w += n < size - *w ? n : size - *w - 1;
    return n;
}

static void url_decode(char *s) {
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') *o++ = ' ';
        else if (*s == '%' && s[1] && s[2]) {
            char h[3] = { s[1], s[2], 0 };
            *o++ = (char)strtol(h, NULL, 16);
            s += 2;
        } else *o++ = *s;
    }
    *o = 0;
}

// Copies query parameter `key` into out (decoded). Returns false if absent.
static bool query_param(const char *query, const char *key, char *out, size_t size) {
    size_t kl = strlen(key);
    for (const char *p = query; p && *p;) {
        if (strncmp(p, key, kl) == 0 && p[kl] == '=') {
            const char *v = p + kl + 1;
            size_t n = strcspn(v, "&");
            if (n >= size) n = size - 1;
            memcpy(out, v, n);
            out[n] = 0;
            url_decode(out);
            return true;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return false;
}

static void set_response(conn_t *c, int code, const char *ctype, const void *body, uint32_t len, const char *extra) {
    const char *status = code == 200 ? "OK" : code == 303 ? "See Other" : code == 404 ? "Not Found" :
                         code == 503 ? "Busy" : "Bad Request";
    c->hdr_len = (uint16_t)snprintf(c->hdr, sizeof c->hdr,
        "HTTP/1.0 %d %s\r\nContent-Type: %s\r\nContent-Length: %lu\r\nCache-Control: no-store\r\n%sConnection: close\r\n\r\n",
        code, status, ctype, (unsigned long)len, extra ? extra : "");
    c->body = body;
    c->body_len = len;
}

static void redirect_home(conn_t *c) {
    static const char msg[] = "OK";
    set_response(c, 303, "text/plain", msg, sizeof msg - 1, "Location: /\r\n");
}

// ---------------------------------------------------------------------------------------
// Pages

static const char *auth_name(uint8_t a) {
    static const char *n[] = { "none", "cert requested", "cert receiving", "challenge sent", "done" };
    return a < 5 ? n[a] : "?";
}

static int build_status_json(char *b, int size) {
    const usb_dev_status_t *u = usb_dev_status();
    const iap_status_t *i = iap_status();
    flashlog_stats_t l = flashlog_get_stats();
    const config_t *cfg = app_config();
    int w = 0;
    appendf(b, &w, size,
        "{\"fw\":\"%s\",\"uptime_s\":%lu,\"preset\":%u,\"preset_name\":\"%s\",\"pid\":\"0x%04X\",\"layout\":%u,"
        "\"hid_desc\":%u,\"idps\":%u,\"ipod_auth\":%u,",
        FW_VERSION, (unsigned long)(time_us_64() / 1000000), cfg->preset,
        cfg->preset < config_preset_count ? config_presets[cfg->preset].name : "?", cfg->usb_pid,
        cfg->layout, cfg->hid_desc, cfg->idps, cfg->ipod_auth);
    appendf(b, &w, size,
        "\"usb\":{\"bus_resets\":%lu,\"setups\":%lu,\"config\":%u,\"suspended\":%s,\"hid_active\":%s,"
        "\"audio_alt\":%u,\"sample_rate\":%lu,\"iso_packets\":%lu,\"iso_missed\":%lu,\"hid_out\":%lu,"
        "\"hid_in\":%lu,\"stalls\":%lu,\"vendor_reqs\":%lu,\"msc_cmds\":%lu},",
        (unsigned long)u->bus_resets, (unsigned long)u->setups, u->config_value, u->suspended ? "true" : "false",
        u->hid_active ? "true" : "false", u->audio_alt, (unsigned long)u->sample_rate,
        (unsigned long)u->iso_packets, (unsigned long)u->iso_missed, (unsigned long)u->hid_out_reports,
        (unsigned long)u->hid_in_reports, (unsigned long)u->stalls, (unsigned long)u->vendor_reqs,
        (unsigned long)u->msc_cmds);
    appendf(b, &w, size,
        "\"iap\":{\"rx\":%lu,\"tx\":%lu,\"unhandled\":%lu,\"identified\":%s,\"lingoes\":\"0x%08lX\","
        "\"device_id\":\"0x%08lX\",\"idps\":%s,\"trx\":%s,\"auth\":\"%s\",\"extended\":%s,"
        "\"pb_notify\":\"0x%08lX\",\"remote_notify\":\"0x%08lX\",\"acc_rate\":%lu,\"cert_len\":%lu,"
        "\"last\":\"L%02X C%04X\"},",
        (unsigned long)i->rx_packets, (unsigned long)i->tx_packets, (unsigned long)i->unhandled,
        i->identified ? "true" : "false", (unsigned long)i->lingoes, (unsigned long)i->device_id,
        i->idps ? "true" : "false", i->trx ? "true" : "false", auth_name(i->auth),
        i->extended_mode ? "true" : "false", (unsigned long)i->pb_notify_mask,
        (unsigned long)i->remote_notify_mask, (unsigned long)i->acc_sample_rate, (unsigned long)i->cert_len,
        i->last_lingo, i->last_lingo_cmd);
    uint32_t t = player_current();
    appendf(b, &w, size,
        "\"player\":{\"track\":%lu,\"title\":\"%s\",\"artist\":\"%s\",\"state\":%u,\"pos_ms\":%lu},"
        "\"log\":{\"session\":%lu,\"used\":%lu,\"capacity\":%lu,\"pending\":%lu,\"dropped\":%lu,"
        "\"records\":%lu,\"full\":%s,\"clearing\":%s,\"ram_only\":%s},\"core1_loops\":%llu}\n",
        (unsigned long)t, player_title(t), player_artist(t), (unsigned)player_state(),
        (unsigned long)player_position_ms(), (unsigned long)l.session_id, (unsigned long)l.used_bytes,
        (unsigned long)l.capacity, (unsigned long)l.pending, (unsigned long)l.dropped,
        (unsigned long)l.records, l.full ? "true" : "false", l.clearing ? "true" : "false",
        l.ram_only ? "true" : "false", (unsigned long long)app_core1_loops());
    return w;
}

static int build_index(char *b, int size) {
    const config_t *cfg = app_config();
    int w = 0;
    appendf(b, &w, size,
        "<!doctype html><html><head><meta name=viewport content='width=device-width'>"
        "<title>Pico iAP Debug</title><style>body{font-family:sans-serif;margin:12px}"
        "pre{background:#eee;padding:6px;white-space:pre-wrap;word-break:break-all;font-size:12px}"
        "a.b,button{display:inline-block;margin:3px;padding:8px 10px;background:#246;color:#fff;"
        "text-decoration:none;border:0;border-radius:4px}</style></head><body>"
        "<h3>Pico iAP Debug</h3><p>Firmware %s &middot; Preset <b>%s</b></p><pre>",
        FW_VERSION, cfg->preset < config_preset_count ? config_presets[cfg->preset].name : "?");
    w += build_status_json(b + w, size - w);
    appendf(b, &w, size,
        "</pre><form action=/marker><input name=text placeholder='Marker-Text' size=18>"
        "<button>Marker setzen</button></form><p>"
        "<a class=b href=/events?n=200>Events</a><a class=b href=/log.bin>Log herunterladen</a>"
        "<a class=b href=/session>Neue Session</a><a class=b href=/>Aktualisieren</a></p><p>Simulator: "
        "<a class=b href=/player?cmd=play>Play</a><a class=b href=/player?cmd=pause>Pause</a>"
        "<a class=b href=/player?cmd=prev>Prev</a><a class=b href=/player?cmd=next>Next</a></p>"
        "<h4>Testprofile (speichert und startet neu)</h4><ul>");
    for (uint32_t i = 0; i < config_preset_count; i++) {
        appendf(b, &w, size, "<li><a href=/preset?id=%lu>%s</a>%s: %s</li>", (unsigned long)i,
                config_presets[i].name, i == cfg->preset ? " (aktiv)" : "", config_presets[i].description);
    }
    appendf(b, &w, size,
        "</ul><p>Flash-Log: <b>%s</b> <a class=b href=/logmode?ram=%u>%s (speichert und startet neu)</a></p>"
        "<p><a class=b href=/reconnect>USB neu verbinden</a><a class=b href=/reboot>Neustart</a>"
        "<a class=b href=/bootsel>BOOTSEL</a></p><p><a href=/clear>Logs l&ouml;schen...</a></p></body></html>",
        cfg->log_ram_only ? "aus (nur RAM)" : "an", cfg->log_ram_only ? 0u : 1u,
        cfg->log_ram_only ? "Einschalten" : "Ausschalten");
    return w;
}

// Renders the last n records of the current session.
static int build_events(char *b, int size, uint32_t n) {
    uint32_t used;
    const uint8_t *r = flashlog_region(&used);
    flashlog_stats_t st = flashlog_get_stats();

    // Locate the start of the current session: last page-aligned session record.
    uint32_t start = 0;
    for (uint32_t off = used & ~0xFFu; ; off -= 256) {
        const plog_hdr_t *h = (const plog_hdr_t *)(r + off);
        if (h->magic == PLOG_RECORD_MAGIC && h->type == PLOG_SESSION_START) {
            const plog_session_t *s = (const plog_session_t *)(r + off + sizeof *h);
            if (memcmp(s->magic, "PLOG", 4) == 0 && s->session_id == st.session_id) { start = off; break; }
        }
        if (off == 0) break;
    }

    // Pass 1: count records; pass 2: render the last n.
    uint32_t total = 0;
    for (uint32_t off = start; off + sizeof(plog_hdr_t) <= used;) {
        const plog_hdr_t *h = (const plog_hdr_t *)(r + off);
        if (h->magic != PLOG_RECORD_MAGIC) { off = (off + 256) & ~0xFFu; continue; }
        total++;
        off += sizeof *h + h->len;
    }
    uint32_t skip = total > n ? total - n : 0;
    int w = 0;
    appendf(b, &w, size, "session %lu, %lu records flushed, showing last %lu\n", (unsigned long)st.session_id,
            (unsigned long)total, (unsigned long)(total - skip));
    uint32_t idx = 0;
    for (uint32_t off = start; off + sizeof(plog_hdr_t) <= used && w < size - 200;) {
        const plog_hdr_t *h = (const plog_hdr_t *)(r + off);
        if (h->magic != PLOG_RECORD_MAGIC) { off = (off + 256) & ~0xFFu; continue; }
        if (idx++ >= skip) {
            w += eventfmt_record(b + w, size - w - 1, h, r + off + sizeof *h);
            b[w++] = '\n';
        }
        off += sizeof *h + h->len;
    }
    b[w] = 0;
    return w;
}

static void handle_request(conn_t *c) {
    char path[160] = {0};
    if (sscanf(c->req, "GET %159s", path) != 1) {
        static const char bad[] = "bad request";
        set_response(c, 400, "text/plain", bad, sizeof bad - 1, NULL);
        return;
    }
    char *query = strchr(path, '?');
    if (query) *query++ = 0;
    char arg[96];

    bool needs_buf = !strcmp(path, "/") || !strcmp(path, "/status.json") || !strcmp(path, "/events");
    if (needs_buf) {
        if (resp_buf_busy) {
            static const char busy[] = "busy, retry";
            set_response(c, 503, "text/plain", busy, sizeof busy - 1, NULL);
            return;
        }
        resp_buf_busy = true;
        c->owns_buf = true;
    }

    if (!strcmp(path, "/")) {
        int n = build_index(resp_buf, sizeof resp_buf);
        set_response(c, 200, "text/html; charset=utf-8", resp_buf, (uint32_t)n, NULL);
    } else if (!strcmp(path, "/status.json")) {
        int n = build_status_json(resp_buf, sizeof resp_buf);
        set_response(c, 200, "application/json", resp_buf, (uint32_t)n, NULL);
    } else if (!strcmp(path, "/events")) {
        uint32_t n = 200;
        if (query_param(query, "n", arg, sizeof arg)) n = (uint32_t)strtoul(arg, NULL, 10);
        int len = build_events(resp_buf, sizeof resp_buf, n ? n : 200);
        set_response(c, 200, "text/plain; charset=utf-8", resp_buf, (uint32_t)len, NULL);
    } else if (!strcmp(path, "/log.bin")) {
        uint32_t used;
        const uint8_t *r = flashlog_region(&used);
        set_response(c, 200, "application/octet-stream", r, used,
                     "Content-Disposition: attachment; filename=\"pico-iap-log.bin\"\r\n");
    } else if (!strcmp(path, "/marker")) {
        static uint16_t marker_no;
        if (!query_param(query, "text", arg, sizeof arg)) arg[0] = 0;
        marker_no++;
        flashlog_write2(PLOG_MARKER, &marker_no, 2, arg, (uint32_t)strlen(arg));
        redirect_home(c);
    } else if (!strcmp(path, "/session")) {
        flashlog_new_session();
        redirect_home(c);
    } else if (!strcmp(path, "/player")) {
        app_cmd_t cmd = 0;
        if (query_param(query, "cmd", arg, sizeof arg)) {
            if (!strcmp(arg, "play")) cmd = APP_CMD_PLAY;
            else if (!strcmp(arg, "pause")) cmd = APP_CMD_PAUSE;
            else if (!strcmp(arg, "next")) cmd = APP_CMD_NEXT;
            else if (!strcmp(arg, "prev")) cmd = APP_CMD_PREV;
        }
        if (cmd) app_post_cmd(cmd);
        redirect_home(c);
    } else if (!strcmp(path, "/preset")) {
        if (query_param(query, "id", arg, sizeof arg)) app_select_preset((uint32_t)strtoul(arg, NULL, 10));
        static const char msg[] = "Profil gespeichert, Neustart...";
        set_response(c, 200, "text/plain; charset=utf-8", msg, sizeof msg - 1, NULL);
    } else if (!strcmp(path, "/logmode")) {
        if (query_param(query, "ram", arg, sizeof arg) && (!strcmp(arg, "0") || !strcmp(arg, "1"))) {
            app_set_log_ram_only(arg[0] == '1');
            static const char msg[] = "Log-Modus gespeichert, Neustart...";
            set_response(c, 200, "text/plain; charset=utf-8", msg, sizeof msg - 1, NULL);
        } else {
            redirect_home(c);
        }
    } else if (!strcmp(path, "/reconnect")) {
        app_post_cmd(APP_CMD_USB_RECONNECT);
        redirect_home(c);
    } else if (!strcmp(path, "/reboot") || !strcmp(path, "/bootsel")) {
        app_request_reboot(!strcmp(path, "/bootsel"));
        static const char msg[] = "Neustart...";
        set_response(c, 200, "text/plain; charset=utf-8", msg, sizeof msg - 1, NULL);
    } else if (!strcmp(path, "/clear")) {
        if (query_param(query, "confirm", arg, sizeof arg) && !strcmp(arg, "YES")) {
            flashlog_request_clear();
            redirect_home(c);
        } else {
            static const char page[] = "<html><body><p>Alle Logs l&ouml;schen?</p>"
                "<a href='/clear?confirm=YES'>Ja, l&ouml;schen</a> &middot; <a href=/>Abbrechen</a></body></html>";
            set_response(c, 200, "text/html", page, sizeof page - 1, NULL);
        }
    } else {
        static const char nf[] = "not found";
        set_response(c, 404, "text/plain", nf, sizeof nf - 1, NULL);
    }
}

// ---------------------------------------------------------------------------------------
// lwIP plumbing

static void conn_close(conn_t *c) {
    if (c->pcb) {
        tcp_arg(c->pcb, NULL);
        tcp_recv(c->pcb, NULL);
        tcp_sent(c->pcb, NULL);
        tcp_err(c->pcb, NULL);
        if (tcp_close(c->pcb) != ERR_OK) tcp_abort(c->pcb);
    }
    if (c->owns_buf) resp_buf_busy = false;
    free(c);
}

static void send_more(conn_t *c) {
    uint32_t total = c->hdr_len + c->body_len;
    while (c->queued < total) {
        uint32_t space = tcp_sndbuf(c->pcb);
        if (space == 0 || tcp_sndqueuelen(c->pcb) >= TCP_SND_QUEUELEN - 1) break;
        const uint8_t *src;
        uint32_t left;
        if (c->queued < c->hdr_len) { src = (const uint8_t *)c->hdr + c->queued; left = c->hdr_len - c->queued; }
        else { src = c->body + (c->queued - c->hdr_len); left = total - c->queued; }
        uint32_t n = left < space ? left : space;
        if (n > TCP_MSS) n = TCP_MSS;
        // Header is copied; body memory (flash or locked buffer) stays valid until acked.
        uint8_t flags = c->queued < c->hdr_len ? TCP_WRITE_FLAG_COPY : 0;
        if (c->queued + n < total) flags |= TCP_WRITE_FLAG_MORE;
        if (tcp_write(c->pcb, src, (u16_t)n, flags) != ERR_OK) break;
        c->queued += n;
    }
    tcp_output(c->pcb);
}

static err_t on_sent(void *arg, struct tcp_pcb *pcb, u16_t len) {
    (void)pcb;
    conn_t *c = arg;
    c->acked += len;
    if (c->acked >= (uint32_t)c->hdr_len + c->body_len) { conn_close(c); return ERR_OK; }
    send_more(c);
    return ERR_OK;
}

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    conn_t *c = arg;
    if (!p) { conn_close(c); return ERR_OK; }
    if (err == ERR_OK && !c->responding) {
        uint16_t room = (uint16_t)(sizeof c->req - 1 - c->req_len);
        uint16_t n = p->tot_len < room ? p->tot_len : room;
        pbuf_copy_partial(p, c->req + c->req_len, n, 0);
        c->req_len = (uint16_t)(c->req_len + n);
        c->req[c->req_len] = 0;
        if (strstr(c->req, "\r\n\r\n") || c->req_len >= sizeof c->req - 1) {
            c->responding = true;
            handle_request(c);
            send_more(c);
        }
    }
    tcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    return ERR_OK;
}

static void on_err(void *arg, err_t err) {
    (void)err;
    conn_t *c = arg;
    if (!c) return;
    c->pcb = NULL;      // pcb already freed by lwIP
    if (c->owns_buf) resp_buf_busy = false;
    free(c);
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err) {
    (void)arg;
    if (err != ERR_OK || !pcb) return ERR_VAL;
    conn_t *c = calloc(1, sizeof *c);
    if (!c) { tcp_abort(pcb); return ERR_ABRT; }
    c->pcb = pcb;
    tcp_arg(pcb, c);
    tcp_recv(pcb, on_recv);
    tcp_sent(pcb, on_sent);
    tcp_err(pcb, on_err);
    return ERR_OK;
}

static bool http_start(void) {
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_ANY);
    if (!pcb || tcp_bind(pcb, IP_ANY_TYPE, 80) != ERR_OK) return false;
    struct tcp_pcb *listen = tcp_listen_with_backlog(pcb, 2);
    if (!listen) return false;
    tcp_accept(listen, on_accept);
    return true;
}

bool wifi_diag_init(bool enable_ap) {
    if (cyw43_arch_init() != 0) {
        flashlog_printf(PLOG_TEXT, "cyw43 init failed");
        return false;
    }
    if (!enable_ap) return true;

    cyw43_arch_enable_ap_mode(WIFI_AP_SSID, WIFI_AP_PASSWORD, CYW43_AUTH_WPA2_AES_PSK);
    ip_addr_t gw, mask;
    IP4_ADDR(ip_2_ip4(&gw), 192, 168, 4, 1);
    IP4_ADDR(ip_2_ip4(&mask), 255, 255, 255, 0);
    dhcp_server_init(&dhcp, &cyw43_state.netif[CYW43_ITF_AP], &gw, &mask);
    ap_running = http_start();
    int32_t ok = ap_running;
    uint8_t ev = 1;
    flashlog_write2(PLOG_WIFI, &ev, 1, &ok, 4);
    return ap_running;
}

void wifi_diag_poll(void) {
    cyw43_arch_poll();
}

bool wifi_diag_ap_running(void) { return ap_running; }
