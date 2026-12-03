/* Headless test for m4rvm.dll: fake RVM machine + z80, drives the M4 ports like the ROM does. */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#define LIB_OPEN(p) ((void *)LoadLibraryA(p))
#define LIB_SYM(h, n) ((void *)GetProcAddress((HMODULE)(h), n))
#define PSEP "\\"
static int file_exists(const char *f) { return GetFileAttributesA(f) != INVALID_FILE_ATTRIBUTES; }
#define RM_FILE(f) DeleteFileA(f)
#define RM_DIR(d) RemoveDirectoryA(d)
#else
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>
#define LIB_OPEN(p) dlopen(p, RTLD_NOW)
#define LIB_SYM(h, n) dlsym(h, n)
#define PSEP "/"
static int file_exists(const char *f) { struct stat st; return stat(f, &st) == 0; }
#define RM_FILE(f) unlink(f)
#define RM_DIR(d) rmdir(d)
#endif
#include <stdint.h>
#include <string.h>

typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32;
typedef void (*z80out)(void *, u16, u8);
typedef void (*mAction)(void *);
typedef void (*mReset)(void *, u32);
typedef struct { int z80, bank, bankD, gate, romSel, reset, mapper, outF, tag; } Off;
typedef void *(*fCreate)(const char *, const char *, int, const char *, char *, int);
typedef int (*fAttach)(void *, void *, const Off *);

static u8 machine[0x400];
static u8 z80[0x100];
static u8 basic[0x4000], ram[4][0x4000];
static u8 *bank[4], *bankD[4];
static const Off O = {0x98, 0xE8, 0x118, 0x273, 0x278, 0x10, 0x48, 0x68, 0xA8};
static int outs, mappers, fails;

static void coreOut(void *z, u16 p, u8 v) { (void)z; (void)p; (void)v; outs++; }
static void coreMapper(void *m) {
  (void)m; mappers++;
  for (int i = 0; i < 3; i++) bank[i] = ram[i];
  bank[3] = (machine[0x273] & 8) ? ram[3] : basic; /* every slot but 7 = BASIC */
}
static void coreReset(void *m, u32 hard) { (void)hard; coreMapper(m); }

#define ZOUT(p, v) (*(z80out *)(z80 + O.outF))(z80, (u16)(p), (u8)(v))
static u8 rd(u16 a) { return bank[a >> 14][a & 0x3FFF]; }
static void m4send(const u8 *pkt, int n) { for (int i = 0; i < n; i++) ZOUT(0xFE00, pkt[i]); ZOUT(0xFC00, 0); }
static void sendcmd(u16 cmd, const void *data, int n) {
  u8 p[600]; p[0] = (u8)(n + 2); p[1] = (u8)cmd; p[2] = (u8)(cmd >> 8);
  memcpy(p + 3, data, n); m4send(p, n + 3);
}
static const char *rstr(u16 a) { static char b[600]; int i = 0; while (i < 599 && rd(a + i)) { b[i] = rd(a + i); i++; } b[i] = 0; return b; }
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } else { printf("ok:   " __VA_ARGS__); printf("\n"); } } while (0)

int main(int argc, char **argv) {
  const char *dll = argv[1], *rom = argv[2], *sd = argv[3];
  void *h = LIB_OPEN(dll);
  if (!h) { printf("cannot load %s\n", dll); return 1; }
  fCreate create = (fCreate)LIB_SYM(h, "m4Create");
  fAttach attach = (fAttach)LIB_SYM(h, "m4Attach");
  memset(basic, 0xBA, sizeof basic);
  *(void **)(machine + O.z80) = z80;
  *(u8 ***)(machine + O.bank) = bank;
  *(u8 ***)(machine + O.bankD) = bankD;
  *(void **)(z80 + O.tag) = machine;
  *(z80out *)(z80 + O.outF) = coreOut;
  *(mAction *)(machine + O.mapper) = coreMapper;
  *(mReset *)(machine + O.reset) = coreReset;
  coreMapper(machine);

  char err[256] = "";
  void *ctx = create(rom, sd, 6, "", err, sizeof err);
  CHECK(ctx != NULL, "m4Create %s", err);
  if (!ctx) return 1;
  CHECK(attach(ctx, machine, &O) == 1, "m4Attach");
  CHECK(attach(ctx, machine, &O) == 1 && *(z80out *)(z80 + O.outF) != coreOut, "second attach does not double-hook");

  /* select ROM 6 (as OUT &DF06 would) and enable upper ROM */
  machine[0x278] = 6; machine[0x273] = 0;
  (*(mAction *)(machine + O.mapper))(machine);
  CHECK(rd(0xC000) == 0x01 && rd(0xFF00) == 0x06 && rd(0xFF01) == 0x02, "M4 ROM mapped at &C000 (type %02X, table version %02X%02X)", rd(0xC000), rd(0xFF01), rd(0xFF00));
  CHECK(mappers >= 2, "core mapper chained");
  machine[0x278] = 7; (*(mAction *)(machine + O.mapper))(machine);
  CHECK(rd(0xC000) == 0xBA, "other ROM slot not hijacked");
  machine[0x278] = 6; machine[0x273] = 8; (*(mAction *)(machine + O.mapper))(machine);
  CHECK(rd(0xC000) == 0, "upper ROM disabled -> RAM");
  machine[0x273] = 0; (*(mAction *)(machine + O.mapper))(machine);

  int o0 = outs; ZOUT(0x7F00, 0x8C);
  CHECK(outs == o0 + 1, "other OUTs passed to core");

  /* C_CONFIG offset 4 = rom number */
  { u8 d[] = {4, 6}; sendcmd(0x43FE, d, 2); }
  CHECK(rd(0xF404) == 6, "C_CONFIG writes rom_config");

  sendcmd(0x4313, NULL, 0);
  CHECK(!strcmp(rstr(0xE803), "/"), "GETPATH root = '%s'", rstr(0xE803));

  /* |DIR legacy listing */
  { u8 d[] = {0}; sendcmd(0x4325, d, 1); }
  int entries = 0, sawGames = 0, sawHello = 0;
  for (int i = 0; i < 50; i++) {
    sendcmd(0x4306, NULL, 0);
    if (rd(0xE800) == 2) break;
    entries++;
    char e[20]; for (int k = 0; k < 17; k++) e[k] = rd(0xE803 + k) & 0x7F; e[17] = 0;
    printf("      DIR [%s] size=%dK\n", e, rd(0xE803 + 18) | rd(0xE803 + 19) << 8);
    if (!strncmp(e, ">GAMES", 6)) sawGames = 1;
    if (!strncmp(e, "HELLO   .TXT   1K", 17)) sawHello = 1;
  }
  CHECK(entries > 0 && sawGames && sawHello, "|DIR lists %d entries incl. >GAMES and HELLO   .TXT   1K", entries);
  /* |LS listing */
  { u8 d[] = {0}; sendcmd(0x4325, d, 1); }
  for (int i = 0; i < 50; i++) {
    u8 d[] = {36}; sendcmd(0x4306, d, 1);
    if (rd(0xE800) == 2) break;
    char n[300]; strcpy(n, rstr(0xE803)); u16 a = (u16)(0xE803 + strlen(n) + 1);
    printf("      LS  [%s] %s\n", n, n[0] == '>' ? "" : rstr(a));
  }

  /* open HELLO.TXT in AMSDOS mode and read it */
  { u8 d[] = "\x01hello.txt"; sendcmd(0x4301, d, sizeof d); }
  CHECK(rd(0xE804) == 0 && rd(0xE803) == 1, "OPEN hello.txt -> fd %d res %d", rd(0xE803), rd(0xE804));
  { u8 d[] = {1}; sendcmd(0x4311, d, 1); }
  u32 sz = rd(0xE803) | rd(0xE804) << 8;
  CHECK(sz == 6, "FSIZE = %u", sz);
  { u8 d[] = {1, 6, 0}; sendcmd(0x4302, d, 3); }
  char txt[8]; for (int i = 0; i < 6; i++) txt[i] = rd(0xE804 + i); txt[6] = 0;
  CHECK(rd(0xE803) == 0, "READ res 0, data '%.5s'", txt);
  { u8 d[] = {1}; sendcmd(0x4307, d, 1); }
  CHECK(rd(0xE803) == 1, "EOF after full read");
  /* READ2 the way cas_in_char does it: size byte 0 */
  { u8 d[] = {1, 0, 0, 0}; sendcmd(0x4305, d, 4); }
  { u8 p[] = {0, 0x12, 0x43, 1, 0, 8}; m4send(p, 6); }
  CHECK(rd(0xE803) == 20 && (rd(0xE804) | rd(0xE805) << 8) == 6 && rd(0xE808) == (u8)txt[0], "READ2 (size byte 0) -> EOF flag 20, 6 bytes at R+8");
  { u8 d[] = {1}; sendcmd(0x4304, d, 1); }
  CHECK(rd(0xE803) == 0, "CLOSE fd 1");
  { u8 d[] = {1}; sendcmd(0x4304, d, 1); }
  CHECK(rd(0xE803) == 255, "CLOSE unopened fd -> 255");

  /* LOAD"NOTEPAD" finds NOTEPAD.BIN */
  { u8 d[] = "\x01NOTEPAD"; sendcmd(0x4301, d, sizeof d); }
  CHECK(rd(0xE804) == 0, "OPEN NOTEPAD (no ext) -> res %d", rd(0xE804));
  { u8 d[] = {1}; sendcmd(0x4304, d, 1); }

  /* missing file */
  { u8 d[] = "\x01nothere.bas"; sendcmd(0x4301, d, sizeof d); }
  CHECK(rd(0xE803) == 0xFF && rd(0xE804) == 4, "OPEN missing -> fd FF, FR_NO_FILE");

  /* write a file through fd 2 like SAVE does, then read it back */
  { u8 d[] = "\x0A" "TEST.BIN"; sendcmd(0x4301, d, sizeof d); }
  CHECK(rd(0xE804) == 0 && rd(0xE803) == 2, "OPENOUT TEST.BIN -> fd 2");
  { u8 d[300]; d[0] = 2; for (int i = 0; i < 252; i++) d[1 + i] = (u8)i; sendcmd(0x4303, d, 253); }
  CHECK(rd(0xE803) == 0, "WRITE 252 bytes");
  { u8 d[] = {2}; sendcmd(0x4304, d, 1); }
  { u8 d[] = "\x01TEST.BIN"; sendcmd(0x4301, d, sizeof d); }
  { u8 d[] = {1}; sendcmd(0x4311, d, 1); }
  CHECK((rd(0xE803) | rd(0xE804) << 8) == 252, "written file size 252");
  { u8 d[] = {1, 0x10, 0, 0, 0}; sendcmd(0x4305, d, 5); }
  { u8 d[] = {1, 1, 0}; sendcmd(0x4302, d, 3); }
  CHECK(rd(0xE804) == 0x10, "SEEK 16 + READ -> %02X", rd(0xE804));
  { u8 d[] = {1}; sendcmd(0x4304, d, 1); }

  /* directories */
  { u8 d[] = "games"; sendcmd(0x4308, d, sizeof d); }
  CHECK(rd(0xE803) == 0, "CD games");
  sendcmd(0x4313, NULL, 0);
  CHECK(!strcmp(rstr(0xE803), "/GAMES"), "GETPATH = '%s'", rstr(0xE803));
  { u8 d[] = "../.."; sendcmd(0x4308, d, sizeof d); }
  sendcmd(0x4313, NULL, 0);
  CHECK(!strcmp(rstr(0xE803), "/"), "cannot escape SD root with .. ('%s')", rstr(0xE803));
  { u8 d[] = "nodir"; sendcmd(0x4308, d, sizeof d); }
  CHECK(rd(0xE803) == 0xFF, "CD to missing dir -> FF");
  { u8 d[] = "NEWDIR"; sendcmd(0x4310, d, sizeof d); }
  CHECK(rd(0xE803) == 0, "MKDIR NEWDIR");
  { u8 d[] = "NEWNAME.BIN\0TEST.BIN"; sendcmd(0x430F, d, sizeof d); }
  CHECK(rd(0xE803) == 0, "RENAME TEST.BIN -> NEWNAME.BIN");
  { u8 d[] = "NEWNAME.BIN"; sendcmd(0x430E, d, sizeof d); }
  CHECK(rd(0xE803) == 0, "ERASE NEWNAME.BIN");
  { u8 d[] = "NEWDIR"; sendcmd(0x430E, d, sizeof d); }
  CHECK(rd(0xE803) == 0, "ERASE NEWDIR");

  /* long file name via 8.3 alias and long name */
  { u8 d[] = "\x81" "A long file name.txt"; sendcmd(0x4301, d, sizeof d); }
  CHECK(rd(0xE804) == 0 && rd(0xE803) >= 3, "real-mode OPEN long name -> fd %d", rd(0xE803));
  { u8 d[] = {rd(0xE803)}; sendcmd(0x4304, d, 1); }

  sendcmd(0x4309, NULL, 0); printf("      FREE: %s", rstr(0xE803));
  sendcmd(0x4324, NULL, 0); printf("      TIME: %s\n", rstr(0xE803));
  sendcmd(0x4323, NULL, 0);
  CHECK(rd(0xE800 + rd(0xE800)) == 0, "NETSTAT status byte at R[R[0]] = 0 ('%s')", rstr(0xE803));

  /* WiFi settings */
  typedef void (*fSetNet)(void *, int, const char *, const char *, const char *);
  typedef u32 (*fGetNet)(void *, int *, char *, char *, char *);
  typedef int (*fSetSd)(void *, const char *);
  fSetNet setNet = (fSetNet)LIB_SYM(h, "m4SetNet");
  fGetNet getNet = (fGetNet)LIB_SYM(h, "m4GetNet");
  fSetSd setSd = (fSetSd)LIB_SYM(h, "m4SetSd");
  CHECK(setNet && getNet && setSd, "network/SD exports present");
  setNet(ctx, 1, "CPC", "Home", "secret");
  sendcmd(0x4323, NULL, 0);
  CHECK(rd(0xE800 + rd(0xE800)) == 5 && strstr(rstr(0xE803), "Home"), "NETSTAT with WiFi on: status 5 ('%s')", rstr(0xE803));
  { u8 d[] = "name=CPC6128, ssid=NETGEAR, pw=12345678, dhcp=1"; sendcmd(0x4321, d, sizeof d); }
  {
    int on; char nm[16], ss[33], pw[65];
    u32 ch = getNet(ctx, &on, nm, ss, pw);
    CHECK(ch > 0 && on && !strcmp(nm, "CPC6128") && !strcmp(ss, "NETGEAR") && !strcmp(pw, "12345678"), "|NETSET updates settings (%s/%s/%s)", nm, ss, pw);
  }
  sendcmd(0x433B, NULL, 0);
  CHECK(!strcmp(rstr(0xE803), "CPC6128") && !strcmp(rstr(0xE803 + 16), "NETGEAR") && rd(0xE803 + 112) != 0,
        "GETNETWORK struct (ip %d.%d.%d.%d)", rd(0xE803 + 112), rd(0xE803 + 113), rd(0xE803 + 114), rd(0xE803 + 115));
  { u8 d[] = "example.com/>web.htm"; sendcmd(0x4320, d, sizeof d); }
  {
    char f[600]; snprintf(f, sizeof f, "%s" PSEP "web.htm", sd);
    CHECK(strstr(rstr(0xE803), "Downloaded") && file_exists(f), "HTTPGET example.com -> web.htm ('%s')", rstr(0xE803));
    RM_FILE(f);
  }
  setNet(ctx, 0, "CPC", "", "");
  { u8 d[] = "example.com/"; sendcmd(0x4320, d, sizeof d); }
  CHECK(strstr(rstr(0xE803), "off") != NULL, "HTTPGET refused with WiFi off ('%s')", rstr(0xE803));

  /* change SD folder */
  {
    char sd2[600]; snprintf(sd2, sizeof sd2, "%s_alt", sd);
    CHECK(setSd(ctx, sd2) == 1, "m4SetSd to new folder");
    char f[700]; snprintf(f, sizeof f, "%s" PSEP "only.txt", sd2);
    FILE *fp = fopen(f, "wb"); fputs("x", fp); fclose(fp);
    { u8 d[] = "\x81" "only.txt"; sendcmd(0x4301, d, sizeof d); }
    CHECK(rd(0xE804) == 0, "file in new SD folder opens");
    { u8 d[] = {rd(0xE803)}; sendcmd(0x4304, d, 1); }
    RM_FILE(f); RM_DIR(sd2);
    setSd(ctx, sd);
  }

  /* ROMWRITE byte 1 of M4 ROM */
  { u8 d[] = {1, 0, 1, 0, 0, 0x55}; sendcmd(0x43FD, d, 6); }
  CHECK(rd(0xC001) == 0x55, "ROMWRITE patches the M4 ROM");
  /* hard reset restores the ROM image */
  (*(mReset *)(machine + O.reset))(machine, 1);
  CHECK(rd(0xC001) == 0x02, "hard reset reloads ROM image");

  printf("\n%s (%d failures)\n", fails ? "FAILED" : "ALL PASSED", fails);
  return fails != 0;
}
