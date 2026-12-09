/* ESP-NOW remote, board rc v0.2: basic firmware. Left / right choose a paired receiver (or ALL), up / stop / down command it.
 * Hold left + right to pair while the receiver has its pairing window open. Protocol: rc_proto.h.
 * Remote and receivers use one fixed radio channel (setting "channel"); the remote does not search other channels.
 * Tunables are kept in flash and changed over USB ("show", "set <name> <value>"). */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_timer.h"
#include "esp_mac.h"
#include "esp_sleep.h"
#include "esp_wifi.h"
#include "esp_now.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "font.h"
#include "rc_crypto.h"

#define PIN_UP 0
#define PIN_DOWN 1
#define PIN_LEFT 3
#define PIN_RIGHT 4
#define PIN_VIB 5
#define PIN_SDA 6
#define PIN_SCL 7
#define PIN_OLED_EN_N 8      /* low = display supply on (also feeds the I2C pull-ups) */
#define PIN_STOP 10
#define PIN_USB 20           /* high while a USB cable is plugged in */
#define ADDR_OLED 0x3C
#define ADDR_GAUGE 0x36
enum { B_UP = 1, B_DOWN = 2, B_LEFT = 4, B_RIGHT = 8, B_VIB = 16, B_STOP = 32 };
static const int PINS[6] = {PIN_UP, PIN_DOWN, PIN_LEFT, PIN_RIGHT, PIN_VIB, PIN_STOP};

/* ---- settings (flash, changed over USB) */
#define SETTINGS(X) \
    X(awake_s, 12, 3, 600, "On battery: sleep this long after the last button, s") \
    X(pair_hold_ms, 2500, 500, 10000, "Hold left + right this long to open the pairing screen, ms") \
    X(pair_window_s, 60, 10, 300, "Pairing: keep asking this long, s") \
    X(ack_ms, 70, 20, 500, "Wait this long for a controller's answer, ms") \
    X(tries, 3, 1, 10, "Sends of one command before giving up") \
    X(channel, 1, 1, 13, "Radio channel shared with the receivers (a receiver that is on Wi-Fi uses its access point's channel)") \
    X(flip, 1, 0, 1, "Turn the picture by 180 degrees (1 on board rc v0.2)") \
    X(contrast, 143, 1, 255, "Display brightness, 1-255")
typedef struct {
#define X(n, d, lo, hi, desc) int n;
    SETTINGS(X)
#undef X
} cfg_t;
static cfg_t cfg;
typedef struct { const char *name; int *v; int def, lo, hi; const char *desc; } field_t;
static const field_t FIELDS[] = {
#define X(n, d, lo, hi, desc) {#n, &cfg.n, d, lo, hi, desc},
    SETTINGS(X)
#undef X
};
#define NFIELDS (int)(sizeof FIELDS / sizeof FIELDS[0])

/* ---- paired controllers */
#define MAX_ENT 16
typedef struct { uint8_t mac[6], key[RC_KEY_LEN]; char name[RC_NAME_LEN]; } ent_t;
static ent_t ent[MAX_ENT];
static int nent;
static uint8_t my_mac[6];
static uint32_t counter;                 /* command counter, never reused: saved in blocks of 64 */
RTC_DATA_ATTR static int rtc_sel;        /* selection kept through sleep */
RTC_DATA_ATTR static uint32_t rtc_counter;

static void store_entries(void)
{
    nvs_handle_t h;
    if (nvs_open("rcb", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "ent", ent, sizeof(ent_t) * nent); nvs_set_i32(h, "n", nent); nvs_commit(h); nvs_close(h);
}

static uint32_t next_counter(void)
{
    counter++;
    if (counter % 64 == 0) { nvs_handle_t h; if (nvs_open("rcb", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u32(h, "ctr", counter + 64); nvs_commit(h); nvs_close(h); } }
    rtc_counter = counter;
    return counter;
}

static void load_all(void)
{
    for (int i = 0; i < NFIELDS; i++) *FIELDS[i].v = FIELDS[i].def;
    nvs_handle_t h;
    if (nvs_open("rcb", NVS_READWRITE, &h) != ESP_OK) return;
    for (int i = 0; i < NFIELDS; i++) { int32_t v; if (nvs_get_i32(h, FIELDS[i].name, &v) == ESP_OK && v >= FIELDS[i].lo && v <= FIELDS[i].hi) *FIELDS[i].v = v; }
    int32_t n = 0; size_t len = sizeof ent;
    if (nvs_get_i32(h, "n", &n) == ESP_OK && n > 0 && n <= MAX_ENT && nvs_get_blob(h, "ent", ent, &len) == ESP_OK) nent = n;
    uint32_t c = 0;
    if (nvs_get_u32(h, "ctr", &c) != ESP_OK) { c = 64; nvs_set_u32(h, "ctr", c); nvs_commit(h); }
    counter = rtc_counter > c ? rtc_counter : c;          /* after a cold start: jump past everything that may have been used */
    if (rtc_counter <= c) { nvs_set_u32(h, "ctr", c + 64); nvs_commit(h); }
    nvs_close(h);
}

/* ---- display */
static i2c_master_bus_handle_t bus;
static i2c_master_dev_handle_t oled, gauge;
static bool has_oled, has_gauge;
static uint8_t fb[4][128];

static void oled_cmd(const uint8_t *c, int n) { uint8_t b[40]; b[0] = 0x00; memcpy(b + 1, c, n); i2c_master_transmit(oled, b, n + 1, 100); }

static void text(int x, int y, const char *s)
{
    for (; *s && x <= 122; s++, x += 6) {
        if (*s < 32 || *s > 126) continue;
        for (int c = 0; c < 6; c++) {
            uint16_t col = FONT[*s - 32][c];
            for (int r = 0; r < 13; r++) if ((col >> r) & 1) { int yy = y + r; if (yy < 32) fb[yy / 8][x + c] |= 1 << (yy % 8); }
        }
    }
}

static void show(const char *l1, const char *l2)
{
    if (!has_oled) return;
    memset(fb, 0, sizeof fb);
    text(0, 1, l1); text(0, 18, l2);
    for (int p = 0; p < 4; p++) {
        uint8_t c[] = {0xB0 | p, 0x00, 0x10}; oled_cmd(c, 3);
        uint8_t b[129]; b[0] = 0x40; memcpy(b + 1, fb[p], 128); i2c_master_transmit(oled, b, 129, 100);
    }
}

static void display_on(void)
{
    gpio_set_level(PIN_OLED_EN_N, 0);
    vTaskDelay(pdMS_TO_TICKS(120));
    has_oled = i2c_master_probe(bus, ADDR_OLED, 50) == ESP_OK; has_gauge = i2c_master_probe(bus, ADDR_GAUGE, 50) == ESP_OK;
    if (!has_oled) return;
    const uint8_t init[] = {0xAE, 0xD5, 0x80, 0xA8, 0x1F, 0xD3, 0x00, 0x40, 0x8D, 0x14, 0x20, 0x02, cfg.flip ? 0xA0 : 0xA1, cfg.flip ? 0xC0 : 0xC8,
                            0xDA, 0x02, 0x81, (uint8_t)cfg.contrast, 0xD9, 0xF1, 0xDB, 0x40, 0xA4, 0xA6, 0xAF};
    oled_cmd(init, sizeof init);
}

/* battery text: "87%" on the cell, "USB" when the gauge only sees the charger (no cell fitted) */
static void battery(char *s, size_t n)
{
    uint8_t reg = 0x02, r[2]; s[0] = 0;
    if (!has_gauge || i2c_master_transmit_receive(gauge, &reg, 1, r, 2, 100) != ESP_OK) return;
    float v = ((r[0] << 8) | r[1]) * 78.125e-6f;
    reg = 0x04; if (i2c_master_transmit_receive(gauge, &reg, 1, r, 2, 100) != ESP_OK) return;
    float pct = ((r[0] << 8) | r[1]) / 256.0f;
    if (pct > 110 || v > 4.35f) snprintf(s, n, "USB"); else snprintf(s, n, "%.0f%%", pct > 100 ? 100 : pct);
}

/* ---- radio */
typedef struct { uint8_t mac[6], len; uint8_t d[96]; } rx_t;
static QueueHandle_t rxq;

static void on_recv(const esp_now_recv_info_t *info, const uint8_t *data, int len)
{
    rx_t m;
    if (len < (int)sizeof(rc_hdr_t) || len > (int)sizeof m.d) return;
    memcpy(m.mac, info->src_addr, 6); m.len = len; memcpy(m.d, data, len);
    xQueueSend(rxq, &m, 0);
}

static void peer(const uint8_t *mac)
{
    if (esp_now_is_peer_exist(mac)) return;
    esp_now_peer_info_t p = {.channel = 0, .ifidx = WIFI_IF_STA, .encrypt = false};
    memcpy(p.peer_addr, mac, 6);
    esp_now_add_peer(&p);
}

static void radio_start(void)
{
    rxq = xQueueCreate(8, sizeof(rx_t));
    esp_event_loop_create_default();
    wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&wc); esp_wifi_set_storage(WIFI_STORAGE_RAM); esp_wifi_set_mode(WIFI_MODE_STA); esp_wifi_start();
    esp_wifi_set_channel(cfg.channel, WIFI_SECOND_CHAN_NONE);
    esp_now_init(); esp_now_register_recv_cb(on_recv);
}

static void hdr(rc_hdr_t *h, int type, uint32_t ctr) { h->magic = RC_MAGIC; h->ver = RC_VER; h->type = type; h->counter = ctr; }

/* one command to one receiver, sent up to "tries" times; returns true with the answer in *a */
static bool command(ent_t *e, int cmd, uint32_t ctr, rc_ack_t *a)
{
    rc_cmd_t c; hdr(&c.h, RC_CMD, ctr); c.cmd = cmd;
    rc_tag(e->key, &c, offsetof(rc_cmd_t, tag), my_mac, e->mac, c.tag);
    peer(e->mac);
    for (int t = 0; t < cfg.tries; t++) {
        rx_t m; while (xQueueReceive(rxq, &m, 0)) {}
        esp_now_send(e->mac, (uint8_t *)&c, sizeof c);
        int64_t until = esp_timer_get_time() + cfg.ack_ms * 1000LL;
        while (esp_timer_get_time() < until) {
            if (!xQueueReceive(rxq, &m, pdMS_TO_TICKS(10))) continue;
            rc_ack_t *r = (rc_ack_t *)m.d; uint8_t tag[RC_TAG_LEN];
            if (m.len != sizeof *r || memcmp(m.mac, e->mac, 6) || r->h.magic != RC_MAGIC || r->h.type != RC_ACK || r->h.counter != ctr) continue;
            rc_tag(e->key, r, offsetof(rc_ack_t, tag), my_mac, e->mac, tag);
            if (memcmp(tag, r->tag, RC_TAG_LEN)) continue;
            *a = *r;
            return true;
        }
    }
    return false;
}

/* ---- the screens */
static int sel;                      /* -1 = ALL, else index into ent */
static char status[24];

static void say(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vsnprintf(status, sizeof status, fmt, ap); va_end(ap); }

static void home(void)
{
    char l1[28], bat[8], l2[28];
    battery(bat, sizeof bat);
    if (!nent) { show("nothing paired", "hold < and > to pair"); return; }
    if (sel < 0) snprintf(l1, sizeof l1, "ALL (%d)", nent); else snprintf(l1, sizeof l1, "%.21s", ent[sel].name);
    snprintf(l2, sizeof l2, "%-16.16s %4s", status, bat);
    show(l1, l2);
}

static const char *state_text(const rc_ack_t *a, int cmd)
{
    static char s[24];
    if (a->result == RC_RES_REFUSED) return "refused";
    if (a->pct == RC_PCT_UNKNOWN) return a->moving ? "moving" : "ok";
    if (!a->moving && a->pct == 0) return "closed";
    if (!a->moving && a->pct == 100) return "open";
    snprintf(s, sizeof s, "%s %d%%", a->moving ? (cmd == RC_OPEN ? "opening" : cmd == RC_CLOSE ? "closing" : "moving") : cmd == RC_STOP ? "stopped" : "at", a->pct);
    return s;
}

static void act(int cmd)
{
    if (!nent) return;
    rc_ack_t a;
    say("..."); home();
    if (sel >= 0) {
        if (command(&ent[sel], cmd, next_counter(), &a)) say("%s", state_text(&a, cmd)); else say("no answer");
        printf("%s: command %d: %s\n", ent[sel].name, cmd, status);
    } else {
        int last_bad = -1;
        for (int i = 0; i < nent; i++) {
            bool ok = command(&ent[i], cmd, next_counter(), &a);
            if (!ok) last_bad = i;
            printf("%s: command %d: %s\n", ent[i].name, cmd, ok ? "ok" : "no answer");
        }
        if (last_bad < 0) say("%s all %d", cmd == RC_OPEN ? "open" : cmd == RC_CLOSE ? "close" : "stop", nent);
        else say("%.10s: none", ent[last_bad].name);
    }
    home();
}

static int buttons(void)
{
    int b = 0;
    for (int i = 0; i < 6; i++) if (gpio_get_level(PINS[i]) == 0) b |= 1 << i;
    return b;
}

static void wait_release(void) { while (buttons() & ~B_VIB) vTaskDelay(pdMS_TO_TICKS(20)); vTaskDelay(pdMS_TO_TICKS(40)); }

static void pairing(void)
{
    show("PAIR: open pairing", "on the receiver");
    wait_release();
    rc_kx_t kx; rc_pair_req_t q; hdr(&q.h, RC_PAIR_REQ, 0);
    if (!rc_kx_start(&kx, q.pub)) { say("pair error"); return; }
    static const uint8_t ALL[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    peer(ALL);
    int64_t until = esp_timer_get_time() + cfg.pair_window_s * 1000000LL;
    say("not paired");
    while (esp_timer_get_time() < until) {
        int b = buttons();
        if (b & B_STOP) { say("pairing ended"); break; }
        if ((b & B_DOWN) && sel >= 0) {                      /* remove the selected entry */
            char l[28]; snprintf(l, sizeof l, "remove %.14s?", ent[sel].name);
            show(l, "stop = yes, up = no"); wait_release();
            while (!(buttons() & (B_STOP | B_UP))) vTaskDelay(pdMS_TO_TICKS(20));
            if (buttons() & B_STOP) { printf("removed %s\n", ent[sel].name); memmove(&ent[sel], &ent[sel + 1], sizeof(ent_t) * (nent - sel - 1)); nent--; sel = -1; store_entries(); say("removed"); }
            else say("kept");
            break;
        }
        esp_now_send(ALL, (uint8_t *)&q, sizeof q);
        rx_t m;
        if (!xQueueReceive(rxq, &m, pdMS_TO_TICKS(300))) continue;
        rc_pair_rsp_t *r = (rc_pair_rsp_t *)m.d; uint8_t key[RC_KEY_LEN], tag[RC_TAG_LEN];
        if (m.len != sizeof *r || r->h.magic != RC_MAGIC || r->h.type != RC_PAIR_RSP || !rc_kx_finish(&kx, r->pub, key)) continue;
        rc_tag(key, r, offsetof(rc_pair_rsp_t, tag), my_mac, m.mac, tag);
        if (memcmp(tag, r->tag, RC_TAG_LEN)) { printf("pair answer with a wrong tag ignored\n"); continue; }
        int i; for (i = 0; i < nent; i++) if (!memcmp(ent[i].mac, m.mac, 6)) break;
        if (i == MAX_ENT) { say("list is full"); break; }
        if (i == nent) nent++;
        memcpy(ent[i].mac, m.mac, 6); memcpy(ent[i].key, key, RC_KEY_LEN);
        memset(ent[i].name, 0, RC_NAME_LEN); strncpy(ent[i].name, r->name, RC_NAME_LEN - 1);
        store_entries(); sel = i; say("paired");
        printf("paired with %s (%02X:%02X:%02X:%02X:%02X:%02X)\n", ent[i].name, m.mac[0], m.mac[1], m.mac[2], m.mac[3], m.mac[4], m.mac[5]);
        break;
    }
    rc_kx_free(&kx);
    wait_release();
}

/* ---- commands over USB */
static void usb_line(char *line)
{
    char k[24]; int v;
    if (!strcmp(line, "show")) {
        for (int i = 0; i < NFIELDS; i++) printf("  %-14s %5d   %s\n", FIELDS[i].name, *FIELDS[i].v, FIELDS[i].desc);
        printf("  paired: %d\n", nent);
        for (int i = 0; i < nent; i++) printf("   %d %-22s %02X:%02X:%02X:%02X:%02X:%02X\n", i + 1, ent[i].name, ent[i].mac[0], ent[i].mac[1], ent[i].mac[2], ent[i].mac[3], ent[i].mac[4], ent[i].mac[5]);
    } else if (sscanf(line, "set %23s %d", k, &v) == 2) {
        for (int i = 0; i < NFIELDS; i++) if (!strcmp(k, FIELDS[i].name)) {
            if (v < FIELDS[i].lo || v > FIELDS[i].hi) { printf("%s must be %d..%d\n", k, FIELDS[i].lo, FIELDS[i].hi); return; }
            *FIELDS[i].v = v; nvs_handle_t h; if (nvs_open("rcb", NVS_READWRITE, &h) == ESP_OK) { nvs_set_i32(h, k, v); nvs_commit(h); nvs_close(h); }
            printf("%s = %d\n", k, v); display_on(); esp_wifi_set_channel(cfg.channel, WIFI_SECOND_CHAN_NONE); return;
        }
        printf("no setting called %s\n", k);
    } else if (!strcmp(line, "forget all")) { nent = 0; sel = -1; store_entries(); printf("all pairings removed\n"); }
    else if (line[0]) printf("commands: show | set <name> <value> | forget all\n");
}

static void usb_poll(void)
{
    static char line[80]; static int n;
    for (int c; (c = getchar()) != EOF; ) {
        if (c == '\n' || c == '\r') { line[n] = 0; n = 0; usb_line(line); }
        else if (n < (int)sizeof line - 1) line[n++] = c;
    }
}

static void go_to_sleep(void)
{
    rtc_sel = sel; rtc_counter = counter;
    uint8_t off = 0xAE; oled_cmd(&off, 1);
    gpio_set_level(PIN_OLED_EN_N, 1);
    esp_wifi_stop();
    uint64_t mask = (1ULL << PIN_UP) | (1ULL << PIN_DOWN) | (1ULL << PIN_LEFT) | (1ULL << PIN_RIGHT);
    for (int i = 0; i < 5; i++) { gpio_pullup_en(PINS[i]); gpio_pulldown_dis(PINS[i]); }
    gpio_hold_en(PIN_OLED_EN_N); gpio_deep_sleep_hold_en();
    esp_deep_sleep_enable_gpio_wakeup(mask, ESP_GPIO_WAKEUP_GPIO_LOW);
    printf("sleeping\n");
    esp_deep_sleep_start();
}

void app_main(void)
{
    gpio_deep_sleep_hold_dis(); gpio_hold_dis(PIN_OLED_EN_N);
    for (int i = 0; i < 6; i++) { gpio_reset_pin(PINS[i]); gpio_set_direction(PINS[i], GPIO_MODE_INPUT); gpio_set_pull_mode(PINS[i], GPIO_PULLUP_ONLY); }
    gpio_reset_pin(PIN_USB); gpio_set_direction(PIN_USB, GPIO_MODE_INPUT); gpio_set_pull_mode(PIN_USB, GPIO_FLOATING);
    gpio_reset_pin(PIN_OLED_EN_N); gpio_set_direction(PIN_OLED_EN_N, GPIO_MODE_OUTPUT); gpio_set_level(PIN_OLED_EN_N, 0);
    int woke = buttons();                                    /* the button that woke the remote is still down */
    bool from_sleep = esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_GPIO;
    if (nvs_flash_init() != ESP_OK) { nvs_flash_erase(); nvs_flash_init(); }
    load_all();
    esp_read_mac(my_mac, ESP_MAC_WIFI_STA);
    i2c_master_bus_config_t bc = {.i2c_port = I2C_NUM_0, .sda_io_num = PIN_SDA, .scl_io_num = PIN_SCL, .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7};
    i2c_new_master_bus(&bc, &bus);
    i2c_device_config_t dc = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = ADDR_OLED, .scl_speed_hz = 400000};
    i2c_master_bus_add_device(bus, &dc, &oled);
    dc.device_address = ADDR_GAUGE; dc.scl_speed_hz = 100000;
    i2c_master_bus_add_device(bus, &dc, &gauge);
    display_on();
    radio_start();
    sel = (from_sleep && rtc_sel < nent) ? rtc_sel : (nent > 1 ? -1 : nent - 1);      /* after sleep: the entry used last */
    printf("\nremote %02X:%02X:%02X:%02X:%02X:%02X, %d paired, counter %u, %s\n", my_mac[0], my_mac[1], my_mac[2], my_mac[3], my_mac[4], my_mac[5], nent, (unsigned)counter,
           from_sleep ? "woken by a button" : "started");
    say(""); home();

    int was = from_sleep ? 0 : woke;                         /* after a wake-up the held button counts as a fresh press */
    int64_t last_use = esp_timer_get_time(), both_since = 0;
    while (1) {
        int b = buttons() & ~B_VIB, hit = b & ~was;
        int64_t now = esp_timer_get_time();
        if (b) last_use = now;
        if ((b & (B_LEFT | B_RIGHT)) == (B_LEFT | B_RIGHT)) {
            if (!both_since) both_since = now;
            else if (now - both_since > cfg.pair_hold_ms * 1000LL) { pairing(); both_since = 0; home(); last_use = esp_timer_get_time(); b = 0; }
        } else {
            both_since = 0;
            if (hit & B_STOP) act(RC_STOP);
            else if (hit & B_UP) act(RC_OPEN);
            else if (hit & B_DOWN) act(RC_CLOSE);
            else if ((hit & (B_LEFT | B_RIGHT)) && nent) {       /* ALL, 1, 2, ... n, ALL; ALL only when there are two or more */
                int lo = nent > 1 ? -1 : 0, d = (hit & B_RIGHT) ? 1 : -1;
                sel += d; if (sel >= nent) sel = lo; if (sel < lo) sel = nent - 1;
                say(""); home();
            }
        }
        was = b;
        usb_poll();
        static int t; if (++t % 250 == 0) home();              /* battery value every 5 s */
        if (!gpio_get_level(PIN_USB) && now - last_use > cfg.awake_s * 1000000LL) go_to_sleep();
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
