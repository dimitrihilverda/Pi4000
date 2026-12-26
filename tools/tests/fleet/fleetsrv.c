/* Host test: the whole network side of Pi4000 (bm_net.c, bm_netsvc.c, bm_smb.c,
   bm_fleet.c), lwIP and the FAT/exFAT driver on a card image, reachable from
   this machine as 10.77.0.2 through a TAP device - for fleettest.py. The drives
   are those of bm_cfg.c, without the chipset. In the file cmd.txt: "touch 0" is
   the Amiga writing to DF0, "menu 0" / "menu 1" is F12 (blank disk in / eject). Needs root. SPDX-License-Identifier: MIT */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <net/if.h>
#include <linux/if_tun.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "lwip/netif.h"
#include "lwip/dhcp.h"
#include "../../../machine/arm/bm_fat.h"
#include "../../../machine/arm/bm_sd.h"
#include "../../../machine/arm/bm_wlan.h"
void kprintf(const char *f, ...) { va_list v; va_start(v, f); vprintf(f, v); va_end(v); fflush(stdout); }

static FILE *img;
int bm_sd_init(void) { return 0; }
int bm_sd_read(uint32_t l, uint32_t n, void *b) { fseeko(img, (off_t)l * 512, SEEK_SET); return fread(b, 512, n, img) == n ? 0 : -2; }
int bm_sd_write(uint32_t l, uint32_t n, const void *b) { fseeko(img, (off_t)l * 512, SEEK_SET); int r = fwrite(b, 512, n, img) == n ? 0 : -2; fflush(img); return r; }
void bm_sd_set_shared(int on) { (void)on; }
uint32_t bm_sd_sectors(void) { return 0; }

/* the drives: the real bm_cfg.c on a stand-in for the chipset's side */
#include "bm_cfg_host.c"
static uint8_t dimg[4][901120]; static int in[4], dirty[4], nresets;
int aga_disk_drive_present(int d) { return in[d]; }
int aga_disk_drive_dirty(int d) { return dirty[d]; }
int aga_disk_insert_image(int d, const uint8_t *b, uint32_t n) { if (dirty[d]) return -2; if (n != 901120) return 0; memcpy(dimg[d], b, n); in[d] = 1; return 1; }
int aga_boot_insert_adf(int d, const uint8_t *b, uint32_t n, int wp) { (void)d; (void)b; (void)n; (void)wp; return -1; }
int aga_disk_command(unsigned c) { int d = c & 3; if ((c >> 4) != 0xE || dirty[d]) return 0; in[d] = 0; return 1; }
int aga_disk_writeback_take(int d, int idle, uint8_t *o, uint32_t max, uint32_t *n, uint8_t *bits)
{ (void)idle; (void)max; if (!in[d] || !dirty[d]) return 0; memcpy(o, dimg[d], 901120); *n = 901120; memset(bits, 0, 22); bits[0] = 1; dirty[d] = 0; return 1; }
static void drives_start(void)
{
    bm_file_t f; static const char t[] = "floppy0=\nfloppy1=\n";
    sd_ok = 1; lang_en = 1; nfloppy_boot = 2; cur_cfg = 0;
    flp_buf = calloc(1, 1802240); wb_buf = calloc(1, 1802240); flp = calloc(FLP_MAX, sizeof *flp);
    strcpy(cfgs[0].file, "T.uae"); cfgs[0].text = calloc(1, CFG_CAP); strcpy(cfgs[0].text, t); cfgs[0].len = strlen(t);
    bm_fat_create("amiga/config", "T.uae", 0, &f);
}
void frf_vcia_guest_soft_reset_request(void) { printf("RESET %d\n", ++nresets); fflush(stdout); }

/* the WLAN */
static int tap, state = BM_WLAN_CONNECTED; static void (*rxcb)(const uint8_t *, uint32_t);
static const uint8_t mac[6] = { 2, 0, 0, 0xAB, 0xCD, 7 };
const uint8_t *bm_wlan_mac(void) { return mac; }
uint32_t bm_wlan_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000); }
int bm_wlan_state(void) { return state; }
void bm_wlan_set_rx(void (*cb)(const uint8_t *, uint32_t)) { rxcb = cb; }
int bm_wlan_tx(const uint8_t *e, uint32_t n) { return write(tap, e, n) == (ssize_t)n ? 0 : -1; }
void bm_wlan_service(void) { uint8_t b[2000]; for (int i = 0; i < 16; i++) { int n = (int)read(tap, b, sizeof b); if (n <= 0) break; if (rxcb) rxcb(b, (uint32_t)n); } }
void bm_wlan_request_on(int on) { (void)on; }
void bm_wlan_request_join_saved(const char *a, const char *b, int c) { (void)a; (void)b; (void)c; }
void bm_anet_poll(void) {}
int bm_anet_from_wlan(const uint8_t *e, uint32_t n) { (void)e; (void)n; return 0; }
void bm_rtc_set_unix(uint64_t t) { (void)t; }
const char *bm_hd_unit_path(int u) { (void)u; return ""; }
int bm_cd_in_use(const char *p) { (void)p; return 0; }

int main(int argc, char **argv)
{
    bm_file_t f;
    if (argc < 2 || !(img = fopen(argv[1], "r+b")) || bm_fat_mount(1)) { puts("mount failed"); return 1; }
    bm_fat_create("", "amiga", 1, &f);
    const char *dirs[] = { "adf", "dat", "config", "rom" };
    for (int i = 0; i < 4; i++) bm_fat_create("amiga", dirs[i], 1, &f);
    drives_start();
    struct ifreq q; memset(&q, 0, sizeof q); q.ifr_flags = IFF_TAP | IFF_NO_PI; strcpy(q.ifr_name, "tap8");
    tap = open("/dev/net/tun", O_RDWR);
    if (ioctl(tap, TUNSETIFF, &q) < 0) { perror("TUNSETIFF"); return 1; }
    int s = socket(AF_INET, SOCK_DGRAM, 0); struct sockaddr_in *a = (void *)&q.ifr_addr; a->sin_family = AF_INET;
    inet_aton("10.77.0.1", &a->sin_addr); ioctl(s, SIOCSIFADDR, &q);
    inet_aton("255.255.255.0", &a->sin_addr); ioctl(s, SIOCSIFNETMASK, &q);
    ioctl(s, SIOCGIFFLAGS, &q); q.ifr_flags |= IFF_UP | IFF_RUNNING; ioctl(s, SIOCSIFFLAGS, &q);
    fcntl(tap, F_SETFL, O_NONBLOCK);
    bm_net_link(1);
    for (int up = 0;;) {
        bm_net_service();
        if (!up && netif_default) {                       /* no DHCP server here */
            ip4_addr_t ip, nm, gw; up = 1;
            IP4_ADDR(&ip, 10, 77, 0, 2); IP4_ADDR(&nm, 255, 255, 255, 0); IP4_ADDR(&gw, 10, 77, 0, 1);
            dhcp_stop(netif_default); netif_set_addr(netif_default, &ip, &nm, &gw);
            puts("UP"); fflush(stdout);
        }
        FILE *c = fopen("cmd.txt", "r");
        if (c) { char w[16]; int d; if (fscanf(c, "%15s %d", w, &d) == 2) {
            if (!strcmp(w, "touch")) { dimg[d][5000] ^= 0xff; dirty[d] = 1; }
            if (!strcmp(w, "lock")) { if (d) bm_flp_trylock(); else bm_flp_unlock(); }
            if (!strcmp(w, "menu")) { if (d) bm_flp_eject(0); else { bm_flp_root(0); bm_flp_list(); int i = bm_flp_new_blank(); printf("MENU %d %d\n", i, bm_flp_insert(i, 0)); } } } fclose(c); remove("cmd.txt"); }
        usleep(100);
    }
}
