/* bm_fleet.c — Pi4000: the Fleet of the GTi, the Gotek Touchscreen Interface
 * (official firmware: github.com/mesarim/Gotek-Touchscreen-interface). The screen finds this
 * Amiga on the WLAN, puts disks into DF0 / DF1 and takes them out.
 *
 *  Found:    a JSON line on UDP 51703 every 12 s, when a disk changes, and in
 *            answer to a screen's own line. "board":"fluxdrive" is the kind of
 *            drive the screens know to take one Amiga disk of 880 KB, or two.
 *  Commands: TCP 3333, one per connection. A disk is its size (4 bytes, high
 *            byte first) and its bytes; the answer is 1 and the disk's number
 *            (4 bytes, low byte first), or 0. Size FFFFFFFF: a command byte
 *            follows. The name (06) and the drive (11) of a disk come before
 *            it, on connections of their own: kept per sender.
 *
 * A disk is received into memory, then written to amiga/adf/Fleet and inserted
 * from there like one chosen with F12: what the Amiga writes is saved to that
 * file, and it is still in the drive after a restart. A file with other
 * contents is never overwritten, the new one becomes "name (2).adf".
 *
 * Runs on core 2 with the rest of the network. The lwIP callbacks only collect
 * bytes; card, drives and closing are done in bm_fleet_poll().
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <support.h>
#include <tlsf.h>
#include "bm_fat.h"
#include "bm_wlan.h"
#include "bm_version.h"

#include "lwip/tcp.h"
#include "lwip/udp.h"
#include "lwip/netif.h"

extern void kprintf(const char *fmt, ...);
extern int snprintf(char *buf, size_t size, const char *fmt, ...);
extern uint32_t bm_net_rand(void);
extern int bm_net_ip(char *out);
/* bm_cfg.c */
extern int  bm_flp_trylock(void);              /* 1: ours, until bm_flp_unlock() */
extern void bm_flp_unlock(void);
extern int  bm_flp_flush_locked(int drive);
extern int  bm_flp_insert_locked(const char *path, int drive);      /* 1 = ok */
extern int  bm_flp_eject_locked(int drive);                         /* 1 = ok */
extern const char *bm_flp_path(int drive);
extern int  bm_osd_nfloppy_boot(void);

#define DISK     901120u
#define PORT     3333
#define FOUND    51703
#define CONNS    4
#define STEP     (64u * 1024u)                 /* to the card per round */
#define DIR      "amiga/adf/Fleet"
#define NAMELEN  80

static int started;
static struct udp_pcb *udp;
static uint8_t *disk;                          /* one image; taken at the first disk, then kept */
static uint32_t uid_next;
static uint32_t uid[2];
static char     was[2][160];                   /* what was in the drive at the last look */
static int      soon;
static uint32_t said;

/* ---- what a sender said about its next disk ---- */
typedef struct { uint32_t ip, at; int drive; char name[NAMELEN + 1]; } note_t;
static note_t notes[CONNS];

static note_t *note_of(uint32_t ip, int make)
{
    uint32_t now = bm_wlan_ms();
    note_t *old = &notes[0];
    for (int i = 0; i < CONNS; i++) {
        if (notes[i].ip && now - notes[i].at > 150000u) notes[i].ip = 0;
        if (notes[i].ip == ip) { if (make) notes[i].at = now; return &notes[i]; }
    }
    if (!make) return 0;
    for (int i = 0; i < CONNS; i++) {
        if (!notes[i].ip) { old = &notes[i]; break; }
        if (now - notes[i].at > now - old->at) old = &notes[i];
    }
    memset(old, 0, sizeof *old);
    old->ip = ip; old->at = now;
    return old;
}

/* The name the screen gave, as a file name without ".adf": UTF-8 -> Latin-1
   (bm_fat), nothing a card or a path cannot hold. */
static void clean_name(const uint8_t *in, int n, char *out)
{
    int o = 0;
    for (int i = 0; i < n && o < NAMELEN; ) {
        unsigned c = in[i++];
        if (c >= 0x80) {
            unsigned v = '_';
            if ((c & 0xe0) == 0xc0 && i < n && (in[i] & 0xc0) == 0x80) {
                v = ((c & 0x1f) << 6) | (in[i] & 0x3f);
                if (v < 0xa0 || v > 0xff) v = '_';
            }
            while (i < n && (in[i] & 0xc0) == 0x80) i++;
            c = v;
        }
        if (c < 0x20 || c == 0x7f) continue;
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') c = '_';
        if (!o && (c == '.' || c == ' ')) continue;
        out[o++] = (char)c;
    }
    out[o] = 0;
    if (o >= 4 && out[o - 4] == '.' && (out[o - 3] | 32) == 'a' && (out[o - 2] | 32) == 'd' && (out[o - 1] | 32) == 'f') out[o -= 4] = 0;
    while (o && (out[o - 1] == ' ' || out[o - 1] == '.')) out[--o] = 0;
    if (!o) memcpy(out, "Disk", 5);
}

/* ---- the drives ---- */
static int drives(void) { return bm_osd_nfloppy_boot() > 1 ? 2 : 1; }
static uint32_t new_uid(void) { if (!++uid_next) ++uid_next; return uid_next; }

/* F12, the file page or the screen: whoever changes a disk, it gets a number */
static void look(void)
{
    for (int d = 0; d < 2; d++) {
        const char *p = bm_flp_path(d);
        if (!strcmp(p, was[d])) continue;
        size_t n = strlen(p);
        if (n > sizeof was[d] - 1) n = sizeof was[d] - 1;
        memcpy(was[d], p, n);
        was[d][n] = 0;
        if (n) uid[d] = new_uid();
        soon = 1;
    }
}

/* ---- found ---- */

/* the disk's file name in JSON, UTF-8, at most max bytes */
static void jname(char *out, int max, const char *path)
{
    const char *b = path;
    int o = 0;
    for (const char *p = path; *p; p++) if (*p == '/') b = p + 1;
    for (; *b; b++) {
        unsigned char c = (unsigned char)*b;
        if (o + 2 > max) break;
        if (c < 0x20) continue;
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
        else if (c >= 0x80) { out[o++] = (char)(0xc0 | (c >> 6)); out[o++] = (char)(0x80 | (c & 0x3f)); }
        else out[o++] = (char)c;
    }
    out[o] = 0;
}
static void hello(void)
{
    char j[600], ip[16], n0[100], n1[100];
    struct netif *nif = netif_default;
    if (!udp || !nif || !bm_net_ip(ip)) return;
    const uint8_t *m = bm_wlan_mac();
    int two = drives() > 1, l0 = was[0][0] != 0, l1 = was[1][0] != 0;
    jname(n0, two ? 60 : 96, was[0]);
    jname(n1, 60, was[1]);
    /* the id is high: the lowest one of a fleet answers to gotekomega.local */
    int n = snprintf(j, sizeof j,
        "{\"gti\":1,\"id\":\"FF%02X%02X%02X%02X%02X\",\"name\":\"Pi4000\",\"ip\":\"%s\",\"board\":\"fluxdrive\",\"fw\":\"%s\","
        "\"hd\":false,\"port\":80,\"tcp\":%d,\"loaded\":%s,\"disk\":\"%s\",\"amiga\":true,\"load_id\":%u,\"dirty\":0,\"wp\":false,"
        "\"stored\":true,\"tag\":\"%02X%02X\",\"lk\":0,\"lkd\":0,\"enr\":0",
        m[1], m[2], m[3], m[4], m[5], ip, BM_VERSION, PORT, l0 ? "true" : "false", n0, (unsigned)uid[0], m[4], m[5]);
    if (two && n > 0 && n < (int)sizeof j)
        n += snprintf(j + n, sizeof j - (size_t)n,
            ",\"df1\":1,\"loaded1\":%s,\"disk1\":\"%s\",\"load_id1\":%u,\"dirty1\":0,\"wp1\":false,\"stored1\":true",
            l1 ? "true" : "false", n1, (unsigned)uid[1]);
    if (n <= 0 || n > (int)sizeof j - 2) return;             /* the screen reads 599 bytes */
    j[n++] = '}';
    /* some access points pass on only one of the two */
    ip_addr_t to[2];
    ip_addr_copy(to[0], *IP_ADDR_BROADCAST);
    ip_addr_set_ip4_u32(&to[1], netif_ip4_addr(nif)->addr | ~netif_ip4_netmask(nif)->addr);
    for (int i = 0; i < 2; i++) {
        struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)n, PBUF_RAM);
        if (!p) return;
        pbuf_take(p, j, (u16_t)n);
        udp_sendto(udp, p, &to[i], FOUND);
        pbuf_free(p);
    }
}
static int has(const char *s, int n, const char *w)
{
    int l = (int)strlen(w);
    for (int i = 0; i + l <= n; i++) if (!memcmp(s + i, w, (size_t)l)) return 1;
    return 0;
}
static void heard(void *arg, struct udp_pcb *u, struct pbuf *p, const ip_addr_t *from, u16_t port)
{
    char b[600];
    (void)arg; (void)u; (void)from; (void)port;
    if (!p) return;
    int n = pbuf_copy_partial(p, b, sizeof b, 0);
    pbuf_free(p);
    if (has(b, n, "\"gti\":1") && has(b, n, "\"role\":\"panel\"")) soon = 1;
}

/* ---- the commands ---- */

enum { P_HEAD, P_ARGS, P_DISK, P_REFUSE,       /* bytes are still coming */
       P_DO,                                   /* a whole command */
       P_NAME, P_SAVE, P_INSERT,               /* a whole disk, step by step */
       P_LINGER,                               /* answered, the other side closes */
       P_END };

typedef struct {
    struct tcp_pcb *pcb;                       /* 0: gone */
    int used, phase;
    uint32_t ip, at;                           /* the sender; when it last sent, or the phase began */
    uint8_t  in[270]; int n;                   /* size, command, arguments */
    uint32_t left, got;                        /* of the disk */
    int      drive, nth, made;
    char     name[NAMELEN + 1], file[NAMELEN + 12], path[sizeof DIR + NAMELEN + 14];
    bm_file_t f;
} fc_t;
static fc_t conn[CONNS];
static fc_t *owner;                            /* who has `disk` */

static void phase(fc_t *c, int p) { c->phase = p; c->at = bm_wlan_ms(); }

static void answer(fc_t *c, const void *b, int n)
{
    if (c->pcb && tcp_write(c->pcb, b, (u16_t)n, TCP_WRITE_FLAG_COPY) == ERR_OK) tcp_output(c->pcb);
}
static void finish(fc_t *c, int ok)
{
    uint8_t b = (uint8_t)(ok ? 1 : 0);
    if (owner == c) owner = 0;
    answer(c, &b, 1);
    phase(c, P_END);
}

/* how many bytes the command needs in all, with its FFFFFFFF; what is known so far */
static int need(const fc_t *c)
{
    if (c->n < 5) return 5;
    switch (c->in[4]) {
    case 0x06: return c->n < 6 ? 6 : 6 + c->in[5];                     /* name: length, text */
    case 0x0A: return c->n < 13 ? 13 : 13 + c->in[12];                 /* claim: 7 bytes, length, text */
    case 0x10: case 0x11: case 0x12: case 0x13: return 6;
    default:   return 5;
    }
}
static void head(fc_t *c)
{
    uint32_t size = ((uint32_t)c->in[0] << 24) | ((uint32_t)c->in[1] << 16) | ((uint32_t)c->in[2] << 8) | c->in[3];
    if (size == 0xffffffffu) { c->phase = P_ARGS; return; }
    note_t *o = note_of(c->ip, 0);
    c->drive = o ? o->drive : 0;
    memcpy(c->name, o && o->name[0] ? o->name : "Disk", o && o->name[0] ? sizeof c->name : 5);
    if (o) o->ip = 0;                                                  /* for one disk */
    c->left = size > 2u * 1024u * 1024u ? 2u * 1024u * 1024u : size;   /* what is refused: not without end */
    c->got = 0;
    if (size == DISK && !owner && c->drive < drives()) {
        if (!disk) disk = tlsf_malloc(tlsf, DISK);
        if (disk) { owner = c; c->phase = P_DISK; return; }
    }
    kprintf("[FLEET] refused: %u bytes for DF%d\n", (unsigned)size, c->drive);
    c->phase = size ? P_REFUSE : P_DO;                                 /* read them all, or our answer is lost */
    if (!size) c->in[4] = 0;
}

static err_t fc_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    fc_t *c = arg;
    (void)err;
    if (!p) {                                                          /* the other side closed */
        if (c && c->phase < P_DO) { if (owner == c) owner = 0; c->phase = P_END; }
        else if (c && c->phase == P_LINGER) c->phase = P_END;
        return ERR_OK;
    }
    uint32_t len = p->tot_len, at = 0;
    tcp_recved(pcb, (u16_t)len);
    if (c) c->at = c->phase < P_DO ? bm_wlan_ms() : c->at;
    while (c && at < len) {
        if (c->phase == P_HEAD || c->phase == P_ARGS) {
            c->in[c->n++] = pbuf_get_at(p, (u16_t)at++);
            if (c->phase == P_HEAD && c->n == 4) head(c);
            else if (c->phase == P_ARGS && c->n >= need(c)) phase(c, P_DO);
        } else if (c->phase == P_DISK || c->phase == P_REFUSE) {
            uint32_t k = len - at;
            if (k > c->left) k = c->left;
            if (c->phase == P_DISK) pbuf_copy_partial(p, disk + c->got, (u16_t)k, (u16_t)at);
            c->got += k; c->left -= k; at += k;
            if (!c->left) {
                if (c->phase == P_DISK) { c->nth = 1; phase(c, P_NAME); }
                else { c->in[4] = 0; phase(c, P_DO); }
            }
        } else { if (c->phase == P_LINGER) c->phase = P_END; break; }  /* nothing more is expected */
    }
    pbuf_free(p);
    return ERR_OK;
}
static void fc_err(void *arg, err_t err)
{
    fc_t *c = arg;
    (void)err;
    if (!c) return;
    c->pcb = 0;                                                        /* already freed by lwIP */
    if (c->phase < P_DO) { if (owner == c) owner = 0; c->phase = P_END; }
}
static err_t fc_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
    (void)arg;
    if (err != ERR_OK || !pcb) return ERR_VAL;
    for (int i = 0; i < CONNS; i++) {
        fc_t *c = &conn[i];
        if (c->used) continue;
        memset(c, 0, sizeof *c);
        c->used = 1;
        c->pcb = pcb;
        c->ip = ip_addr_get_ip4_u32(&pcb->remote_ip);
        phase(c, P_HEAD);
        tcp_arg(pcb, c);
        tcp_recv(pcb, fc_recv);
        tcp_err(pcb, fc_err);
        tcp_nagle_disable(pcb);
        return ERR_OK;
    }
    tcp_abort(pcb);
    return ERR_ABRT;
}

static void little(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint32_t crc32(const uint8_t *p, int n)
{
    uint32_t c = 0xffffffffu;
    while (n--) { c ^= *p++; for (int k = 0; k < 8; k++) c = c & 1 ? (c >> 1) ^ 0xedb88320u : c >> 1; }
    return ~c;
}

static void command(fc_t *c)
{
    const uint8_t *a = c->in + 5;
    int cmd = c->in[4], d = cmd == 0x12 || cmd == 0x13 ? a[0] : 0;
    if (d >= drives()) { finish(c, 0); return; }
    switch (cmd) {
    case 0x01: case 0x12: {             /* the sectors the Amiga changed: none, they are saved here on the card */
        uint8_t r[14 + 220 + 4];
        memset(r, 0, sizeof r);
        memcpy(r, "SV1", 3);
        little(r + 4, uid[d]); little(r + 8, was[d][0] ? DISK : 0);
        r[12] = 220;                                                   /* bytes of the map of 1760 sectors */
        little(r + 234, crc32(r + 14, 220));
        answer(c, r, sizeof r);
        phase(c, P_LINGER);                                            /* it confirms with a byte */
        return;
    }
    case 0x02: {                        /* the state */
        uint8_t r[21];
        memset(r, 0, sizeof r);
        r[0] = 'S'; r[1] = 'T'; r[2] = 1;
        little(r + 3, uid[0]); little(r + 9, 0xffffffffu); little(r + 17, was[0][0] ? DISK : 0);
        answer(c, r, sizeof r);
        phase(c, P_END);
        return;
    }
    case 0x03: case 0x04: case 0x13:    /* eject */
        if (!bm_flp_trylock()) {                                       /* the menu has the drives: again next round */
            if (bm_wlan_ms() - c->at > 2000) finish(c, 0);
            return;
        }
        {
            int ok = bm_flp_eject_locked(d);
            bm_flp_unlock();
            look();
            finish(c, ok);
        }
        return;
    case 0x06: clean_name(a + 1, a[0], note_of(c->ip, 1)->name); finish(c, 1); return;
    case 0x0A: finish(c, 1); return;                                   /* which screen it is: all may */
    case 0x11:                          /* the drive for the next disk */
        if (a[0] >= drives()) { finish(c, 0); return; }
        note_of(c->ip, 1)->drive = a[0];
        finish(c, 1);
        return;
    default: finish(c, 0);              /* also 10, write protect: these disks are written to */
    }
}

/* ---- a whole disk: a file for it, the bytes, into the drive ---- */

static int ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
    }
    return *a == *b;
}
static int same_bytes(const bm_file_t *f)
{
    uint8_t *b = tlsf_malloc(tlsf, STEP);
    int same = b != 0;
    for (uint32_t o = 0; same && o < DISK; o += STEP) {
        uint32_t k = DISK - o > STEP ? STEP : DISK - o;
        if (bm_fat_read_at(f, o, b, k) != (int)k || memcmp(b, disk + o, k)) same = 0;
    }
    if (b) tlsf_free(tlsf, b);
    return same;
}
static void failed(fc_t *c, const char *what, int rc)
{
    kprintf("[FLEET] %s: %s, error %d\n", c->path, what, rc);
    if (c->made) bm_fat_delete(c->path);
    finish(c, 0);
}
static void find_name(fc_t *c)                 /* one candidate a round */
{
    bm_file_t e;
    if (c->nth > 99) { failed(c, "no free name", 0); return; }
    if (c->nth == 1) {
        if (!bm_flp_trylock()) { if (bm_wlan_ms() - c->at > 5000) failed(c, "drives busy", 0); return; }
        bm_flp_flush_locked(c->drive);         /* before a look at the file that is in the drive */
        bm_flp_unlock();
        if (bm_fat_find(DIR, &e)) {
            int rc = bm_fat_create("amiga/adf", "Fleet", 1, &e);
            if (rc && rc != BM_FAT_E_EXISTS) { memcpy(c->path, DIR, sizeof DIR); failed(c, "folder", rc); return; }
        }
        snprintf(c->file, sizeof c->file, "%s.adf", c->name);
    } else snprintf(c->file, sizeof c->file, "%s (%d).adf", c->name, c->nth);
    snprintf(c->path, sizeof c->path, "%s/%s", DIR, c->file);
    c->nth++;
    if (!bm_fat_find(c->path, &e)) {
        for (int d = 0; d < 4; d++) if (d != c->drive && ieq(bm_flp_path(d), c->path)) return;    /* one file, two drives: no */
        if (!e.is_dir && e.size == DISK && same_bytes(&e)) phase(c, P_INSERT);                    /* it is here already */
        return;
    }
    uint64_t total = 0, room = 0;
    if (!bm_fat_space(&total, &room) && room < DISK + 1024u * 1024u) { failed(c, "card full", 0); return; }
    int rc = bm_fat_create(DIR, c->file, 0, &c->f);
    if (rc) { failed(c, "create", rc); return; }
    c->made = 1;
    c->got = 0;
    phase(c, P_SAVE);
}
static void save_step(fc_t *c)
{
    uint32_t k = DISK - c->got > STEP ? STEP : DISK - c->got;
    int rc = bm_fat_write_at(&c->f, c->got, disk + c->got, k);
    if (rc < 0) { failed(c, "write", rc); return; }
    c->got += k;
    if (c->got == DISK) phase(c, P_INSERT);
}
static void insert(fc_t *c)
{
    if (!bm_flp_trylock()) { if (bm_wlan_ms() - c->at > 5000) failed(c, "drives busy", 0); return; }
    int rc = bm_flp_insert_locked(c->path, c->drive);
    bm_flp_unlock();
    if (rc != 1) { failed(c, "insert", rc); return; }
    was[c->drive][0] = 0;                      /* the same file again is a new disk, too */
    look();
    kprintf("[FLEET] DF%d: %s\n", c->drive, c->path);
    uint8_t r[5] = { 1 };
    little(r + 1, uid[c->drive]);
    if (owner == c) owner = 0;
    answer(c, r, sizeof r);
    phase(c, P_END);
}

/* ---- glue ---- */

void bm_fleet_start(void)
{
    if (started) return;
    started = 1;
    uid_next = bm_net_rand() & 0x3fffffff;     /* other numbers than before the restart */
    udp = udp_new_ip_type(IPADDR_TYPE_V4);
    if (udp && udp_bind(udp, IP_ANY_TYPE, FOUND) == ERR_OK) udp_recv(udp, heard, 0);
    struct tcp_pcb *p = tcp_new(), *l = 0;
    if (p && tcp_bind(p, IP_ANY_TYPE, PORT) == ERR_OK) l = tcp_listen_with_backlog(p, CONNS);
    if (l) { tcp_accept(l, fc_accept); kprintf("[FLEET] on port %d\n", PORT); }
    else { if (p) tcp_close(p); kprintf("[FLEET] no port\n"); }
}

void bm_fleet_poll(void)
{
    if (!started) return;
    uint32_t now = bm_wlan_ms();
    for (int i = 0; i < CONNS; i++) {
        fc_t *c = &conn[i];
        if (!c->used) continue;
        switch (c->phase) {
        case P_DO:     command(c); break;
        case P_NAME:   find_name(c); break;
        case P_SAVE:   save_step(c); break;
        case P_INSERT: insert(c); break;
        case P_HEAD: case P_ARGS: if (now - c->at > 5000)  { c->phase = P_END; } break;
        case P_LINGER:            if (now - c->at > 10000) { c->phase = P_END; } break;
        case P_DISK: case P_REFUSE:
            if (now - c->at > 15000) { kprintf("[FLEET] broken off at %u KB\n", (unsigned)(c->got >> 10)); finish(c, 0); }
            break;
        default: break;
        }
        if (c->phase == P_END) {
            struct tcp_pcb *p = c->pcb;
            if (p) {
                tcp_arg(p, 0); tcp_recv(p, 0); tcp_err(p, 0);
                if (tcp_close(p) != ERR_OK) tcp_abort(p);
            }
            c->pcb = 0;
            c->used = 0;
        }
    }
    static uint32_t looked;
    if (now - looked >= 200) { looked = now; look(); }
    if (now - said >= 12000 || (soon && now - said >= 1000)) {
        char ip[16];
        if (!bm_net_ip(ip)) return;
        said = now; soon = 0;
        hello();
    }
}
