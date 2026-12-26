#!/usr/bin/env bash
# The Fleet (bm_fleet.c) and the file page's drive keys, tried on this PC.
# Needs root (TAP device), mkfs.exfat, parted, python3. usage: run.sh [exfat|fat]
set -eu
cd "$(dirname "$0")"
H=$PWD; FS=${1:-exfat}; A=$H/../../../machine/arm; L=$A/ext/lwip/src
T=$(mktemp -d); trap 'pkill -x fleetsrv 2>/dev/null || true; rm -rf "$T"' EXIT
mkdir -p "$T/inc/arch"
printf '#include <stdio.h>\n#include <stdlib.h>\n#define tlsf 0\n#define tlsf_malloc(t,n) malloc(n)\n#define tlsf_free(t,p) free(p)\n' > "$T/inc/tlsf.h"
printf '#include <stdio.h>\n#include <stdlib.h>\n' > "$T/inc/support.h"
cp $A/ext/lwip/port/lwipopts.h "$T/inc/"
cat > "$T/inc/arch/cc.h" <<'EOF'
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define LWIP_PLATFORM_DIAG(x) do { printf x; } while (0)
#define LWIP_PLATFORM_ASSERT(x) do { printf("ASSERT %s %s:%d\n", x, __FILE__, __LINE__); abort(); } while (0)
#define LWIP_RAND() ((u32_t)rand())
EOF
sed 's/__asm__ volatile(/ASMSTUB(/g' $A/bm_cfg.c > "$T/inc/bm_cfg_host.c"      # like scripts/run-host-tests.sh
gcc -O1 -g -w '-DASMSTUB(...)=((void)0)' -DBM_CFG_HOST_TEST -ffunction-sections -fdata-sections -Wl,--gc-sections -fsanitize=address,undefined -DBM_FAT_HOST_TEST -DBM_NET_HOST_TEST -I"$T/inc" -I$L/include -I$A -o "$T/fleetsrv" fleetsrv.c \
    $A/bm_net.c $A/bm_netsvc.c $A/bm_fleet.c $A/bm_smb.c $A/bm_crypto.c $A/bm_fat.c $L/core/*.c $L/core/ipv4/*.c \
    $L/netif/ethernet.c $L/apps/mdns/*.c $L/apps/netbiosns/*.c $L/apps/sntp/*.c
IMG="$T/sd.img"; truncate -s 1G "$IMG"
parted -s "$IMG" mklabel msdos mkpart primary fat32 1MiB 100% 2>/dev/null
if [ "$FS" = exfat ]; then
  printf '\x07' | dd of="$IMG" bs=1 seek=450 conv=notrunc status=none
  truncate -s 1023M "$T/p.img"; mkfs.exfat -q "$T/p.img" >/dev/null
  dd if="$T/p.img" of="$IMG" bs=1M seek=1 conv=notrunc,sparse status=none
else mkfs.fat -F 32 -S 512 -s 8 --offset 2048 "$IMG" >/dev/null; fi
cd "$T"; ./fleetsrv sd.img > srv.log 2>&1 &
for i in $(seq 40); do grep -q "^UP" "$T/srv.log" && break; sleep 0.5; done
cd "$T"; rc=0; python3 "$H/fleettest.py" || rc=1
grep -nE "ASSERT|ERROR|runtime error" srv.log && rc=1
[ $rc = 0 ] || tail -40 srv.log
[ -n "${KEEP:-}" ] && cp page.html srv.log "$KEEP/"
pkill -x fleetsrv || true; sleep 0.3
dd if=sd.img of=p.img bs=1M skip=1 status=none conv=sparse
if [ "$FS" = exfat ]; then fsck.exfat -n p.img 2>&1 | tail -1; else fsck.fat -n p.img 2>&1 | tail -1; fi
exit $rc
