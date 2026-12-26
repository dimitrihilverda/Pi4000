# Disks from a Gotek touchscreen (Fleet)

The **GTi**, the Gotek Touchscreen Interface by Mez and Dimmy (OMEGAWARE), finds
the drives in the home network and sends disks to them ("Fleet"). With this,
Pi4000 is one of these drives: it appears on the screen as "Pi4000", and the
screen puts disks into DF0 and DF1 and takes them out.

The official GTi firmware, with a web flasher and a simulator, is at
**[github.com/mesarim/Gotek-Touchscreen-interface](https://github.com/mesarim/Gotek-Touchscreen-interface)**.

**Tested on the PC only, not on a Pi or with a real screen yet.**

- The Pi's WLAN has to be on (F11). Nothing else has to be set.
- A disk (ADF, 880 KB) is saved to `amiga/adf/Fleet` and goes into the drive
  from there, like one chosen with F12. What the Amiga writes is saved to that
  file, and the disk is still in the drive after a restart.
- A file with other contents is never overwritten: a disk that was written to
  and is sent again becomes `name (2).adf`.
- A disk does not reset the Amiga, so games with several disks work.
- Anyone in the home network can change the disks, as with the file page.
- Not possible: HD disks, and write protect from the screen.

The file page (`http://pi4000.local`) also shows what is in the drives, has a
key for each drive beside every ADF, and can eject a disk and reset the Amiga.

## For developers

`machine/arm/bm_fleet.c`: a JSON line on UDP 51703 every 12 seconds, when a disk
changes and when a screen asks; commands on TCP 3333. The page uses
`POST /api/insert?drive=0&path=adf/x.adf`, `POST /api/eject?drive=0` and
`POST /api/reset`.

The F12 menu and the network can now both change a disk, so `bm_cfg.c` has a
lock around it.

Test on the PC, with the real network, card and drive code (needs root for a TAP
device): `tools/tests/fleet/run.sh exfat`, or `fat`.
