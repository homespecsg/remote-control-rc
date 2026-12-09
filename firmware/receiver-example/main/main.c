/* Receiver example for the ESP-NOW remote (protocol: rc_proto.h). Runs on any ESP32 board; nothing but the chip is needed.
 * It pairs with remotes, checks every command (signature, counter) and answers it. What a command does is in the three
 * functions do_open / do_stop / do_close below: here they only move a pretend position and print a line. Put your motor there.
 *
 * Pairing window: open for PAIR_WINDOW_S after power-up, and again whenever the PAIR_PIN button is pressed.
 * The radio channel is fixed (RADIO_CHANNEL) and must match the remote's setting "channel".
 * A receiver that is also joined to Wi-Fi cannot choose: it sits on its access point's channel. */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/gpio.h"
#include "esp_wifi.h"
#include "esp_now.h"
#include "esp_event.h"
#include "esp_timer.h"
#include "esp_mac.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "rc_crypto.h"

#define RADIO_CHANNEL 1
#define PAIR_PIN 0               /* BOOT button on most ESP32 / ESP32-S3 boards (GPIO 9 on ESP32-C3 boards) */
#define PAIR_WINDOW_S 60
#define NAME "receiver"          /* shown on the remote's display, 23 characters at most */
#define MAX_REM 8

/* ---- the thing being controlled: a pretend curtain that takes 10 s from end to end */
static volatile int target_pct = 0;
static volatile float pos_pct = 0;
static void do_open(void)  { target_pct = 100; printf("OPEN\n"); }
static void do_close(void) { target_pct = 0; printf("CLOSE\n"); }
static void do_stop(void)  { target_pct = (int)pos_pct; printf("STOP at %d %%\n", target_pct); }
static bool is_moving(void) { return (int)pos_pct != target_pct; }

/* ---- paired remotes */
typedef struct { uint8_t mac[6], key[RC_KEY_LEN]; uint32_t counter; } rem_t;
static rem_t rem[MAX_REM];
static int nrem;
static uint8_t my_mac[6];
static volatile int64_t pair_until;
typedef struct { uint8_t mac[6], len; uint8_t d[96]; } rx_t;
static QueueHandle_t rxq;

static void store(void)
{
    nvs_handle_t h;
    if (nvs_open("rem", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "list", rem, sizeof(rem_t) * (nrem ? nrem : 1)); nvs_set_i32(h, "n", nrem); nvs_commit(h); nvs_close(h);
}

static void load(void)
{
    nvs_handle_t h; int32_t n = 0; size_t len = sizeof rem;
    if (nvs_open("rem", NVS_READONLY, &h) != ESP_OK) return;
    if (nvs_get_i32(h, "n", &n) == ESP_OK && n > 0 && n <= MAX_REM && nvs_get_blob(h, "list", rem, &len) == ESP_OK) nrem = n;
    nvs_close(h);
}

static void on_recv(const esp_now_recv_info_t *info, const uint8_t *data, int len)
{
    rx_t m;
    if (len < (int)sizeof(rc_hdr_t) || len > (int)sizeof m.d || ((const rc_hdr_t *)data)->magic != RC_MAGIC) return;
    memcpy(m.mac, info->src_addr, 6); m.len = len; memcpy(m.d, data, len);
    xQueueSend(rxq, &m, 0);
}

static void reply(const uint8_t *mac, const void *pkt, int len)
{
    if (!esp_now_is_peer_exist(mac)) {
        esp_now_peer_info_t p = {.channel = 0, .ifidx = WIFI_IF_STA, .encrypt = false};
        memcpy(p.peer_addr, mac, 6);
        esp_now_add_peer(&p);
    }
    esp_now_send(mac, pkt, len);
}

static void pair(const rx_t *m)
{
    const rc_pair_req_t *q = (const rc_pair_req_t *)m->d;
    if (m->len != sizeof *q || esp_timer_get_time() > pair_until) return;       /* only while the window is open */
    rc_kx_t kx; rc_pair_rsp_t r; uint8_t key[RC_KEY_LEN];
    memset(&r, 0, sizeof r);
    r.h.magic = RC_MAGIC; r.h.ver = RC_VER; r.h.type = RC_PAIR_RSP;
    bool ok = rc_kx_start(&kx, r.pub) && rc_kx_finish(&kx, q->pub, key);
    rc_kx_free(&kx);
    if (!ok) { printf("key agreement failed\n"); return; }
    int i; for (i = 0; i < nrem; i++) if (!memcmp(rem[i].mac, m->mac, 6)) break;
    if (i == MAX_REM) { printf("list is full (%d), pairing refused\n", MAX_REM); return; }
    if (i == nrem) nrem++;
    memcpy(rem[i].mac, m->mac, 6); memcpy(rem[i].key, key, RC_KEY_LEN); rem[i].counter = 0;
    store();
    strlcpy(r.name, NAME, RC_NAME_LEN);
    rc_tag(key, &r, offsetof(rc_pair_rsp_t, tag), m->mac, my_mac, r.tag);
    for (int k = 0; k < 3; k++) { reply(m->mac, &r, sizeof r); vTaskDelay(pdMS_TO_TICKS(40)); }
    pair_until = 0;
    printf("paired with remote %02X:%02X:%02X:%02X:%02X:%02X\n", m->mac[0], m->mac[1], m->mac[2], m->mac[3], m->mac[4], m->mac[5]);
}

static void command(const rx_t *m)
{
    const rc_cmd_t *c = (const rc_cmd_t *)m->d; uint8_t tag[RC_TAG_LEN];
    if (m->len != sizeof *c) return;
    int i; for (i = 0; i < nrem; i++) if (!memcmp(rem[i].mac, m->mac, 6)) break;
    if (i == nrem) return;                                    /* not a remote paired with us */
    rc_tag(rem[i].key, c, offsetof(rc_cmd_t, tag), m->mac, my_mac, tag);
    if (memcmp(tag, c->tag, RC_TAG_LEN)) { printf("command with a wrong signature ignored\n"); return; }
    if (c->h.counter < rem[i].counter) { printf("old command ignored\n"); return; }       /* a recording played back */
    if (c->h.counter > rem[i].counter) {                      /* a repeat of the last one is answered but not carried out again */
        rem[i].counter = c->h.counter;
        if (c->cmd != RC_QUERY) store();
        if (c->cmd == RC_OPEN) do_open(); else if (c->cmd == RC_CLOSE) do_close(); else if (c->cmd == RC_STOP) do_stop();
    }
    rc_ack_t a; memset(&a, 0, sizeof a);
    a.h.magic = RC_MAGIC; a.h.ver = RC_VER; a.h.type = RC_ACK; a.h.counter = c->h.counter;
    a.pct = (uint8_t)(pos_pct + 0.5f); a.moving = is_moving(); a.result = RC_RES_OK;
    rc_tag(rem[i].key, &a, offsetof(rc_ack_t, tag), m->mac, my_mac, a.tag);
    reply(m->mac, &a, sizeof a);
}

static void open_window(void)
{
    pair_until = esp_timer_get_time() + PAIR_WINDOW_S * 1000000LL;
    printf("pairing open for %d s: hold left and right on the remote\n", PAIR_WINDOW_S);
}

void app_main(void)
{
    if (nvs_flash_init() != ESP_OK) { nvs_flash_erase(); nvs_flash_init(); }
    load();
    gpio_reset_pin(PAIR_PIN); gpio_set_direction(PAIR_PIN, GPIO_MODE_INPUT); gpio_set_pull_mode(PAIR_PIN, GPIO_PULLUP_ONLY);
    rxq = xQueueCreate(6, sizeof(rx_t));
    esp_event_loop_create_default();
    wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&wc); esp_wifi_set_storage(WIFI_STORAGE_RAM); esp_wifi_set_mode(WIFI_MODE_STA); esp_wifi_start();
    esp_wifi_set_ps(WIFI_PS_NONE);                             /* always listening */
    esp_wifi_set_channel(RADIO_CHANNEL, WIFI_SECOND_CHAN_NONE);
    esp_wifi_get_mac(WIFI_IF_STA, my_mac);
    esp_now_init(); esp_now_register_recv_cb(on_recv);
    printf("\nreceiver %02X:%02X:%02X:%02X:%02X:%02X on radio channel %d, %d remote(s) paired\n", my_mac[0], my_mac[1], my_mac[2], my_mac[3], my_mac[4], my_mac[5], RADIO_CHANNEL, nrem);
    open_window();

    bool was = false;
    while (1) {
        rx_t m;
        if (xQueueReceive(rxq, &m, pdMS_TO_TICKS(100))) {
            int type = ((rc_hdr_t *)m.d)->type;
            if (type == RC_PAIR_REQ) pair(&m); else if (type == RC_CMD) command(&m);
        }
        bool btn = gpio_get_level(PAIR_PIN) == 0;
        if (btn && !was) open_window();
        was = btn;
        /* the pretend curtain: 1 % every 100 ms towards the target */
        static int64_t last; int64_t now = esp_timer_get_time();
        if (now - last >= 100000) {
            last = now;
            if (pos_pct < target_pct) pos_pct += 1; else if (pos_pct > target_pct) pos_pct -= 1;
        }
    }
}
