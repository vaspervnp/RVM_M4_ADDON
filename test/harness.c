/* Headless test for m4rvm.dll: fake RVM machine + z80, drives the M4 ports like the ROM does. */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
typedef SOCKET tsock;
#define tclose closesocket
#define sleep_ms(n) Sleep(n)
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
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
typedef int tsock;
#define tclose close
#define sleep_ms(n) usleep((n) * 1000)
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

/* ---- sockets: the socket table, and the other end of the connections */
static u16 rd16(u16 a) { return (u16)(rd(a) | rd((u16)(a + 1)) << 8); }
static u16 SI; /* socket table address, from &FF06 */
static u8 st_of(int s) { return rd((u16)(SI + s * 16)); }
static u16 rx_of(int s) { return rd16((u16)(SI + s * 16 + 2)); }
/* Wait the way CPC programs do: read the table while the firmware keeps making OUTs */
static u8 wait_status(int s, u8 busy, int ms) {
  for (int i = 0; i < ms && st_of(s) == busy; i++) { ZOUT(0x7F00, 0x8C); sleep_ms(1); }
  return st_of(s);
}
static u16 wait_rx(int s, u16 want, int ms) {
  for (int i = 0; i < ms && rx_of(s) < want; i++) { ZOUT(0x7F00, 0x8C); sleep_ms(1); }
  return rx_of(s);
}
static int new_socket(void) { u8 d[] = {0, 0, 6}; sendcmd(0x4331, d, 3); return rd(0xE803); }
static void close_socket(int s) { u8 d[] = {(u8)s}; sendcmd(0x4333, d, 1); }
static void cmd_ip_port(u16 cmd, int s, u8 a, u8 b, u8 c, u8 d4, u16 port) {
  u8 d[7] = {(u8)s, d4, c, b, a, (u8)port, (u8)(port >> 8)}; /* address as a little-endian number */
  sendcmd(cmd, d, 7);
}
static void net_send(int s, const char *txt) {
  u8 d[300]; u16 n = (u16)strlen(txt);
  d[0] = (u8)s; d[1] = (u8)n; d[2] = (u8)(n >> 8); memcpy(d + 3, txt, n);
  sendcmd(0x4334, d, 3 + n);
}
static const char *net_recv(int s, u16 want) {
  static char b[300];
  u8 d[] = {(u8)s, (u8)want, (u8)(want >> 8)};
  sendcmd(0x4335, d, 3);
  u16 n = rd16(0xE804);
  for (int i = 0; i < n && i < 299; i++) b[i] = (char)rd((u16)(0xE806 + i));
  b[n < 299 ? n : 299] = 0;
  return b;
}
static tsock tcp_listen(u16 *port) {
  tsock s = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a;
  memset(&a, 0, sizeof a);
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(0x7F000001);
  bind(s, (struct sockaddr *)&a, sizeof a);
  listen(s, 4);
  socklen_t l = sizeof a;
  getsockname(s, (struct sockaddr *)&a, &l);
  *port = ntohs(a.sin_port);
  return s;
}
static tsock tcp_connect(u16 port) {
  tsock s = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a;
  memset(&a, 0, sizeof a);
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(0x7F000001);
  a.sin_port = htons(port);
  connect(s, (struct sockaddr *)&a, sizeof a);
  return s;
}
static u16 free_port(void) { u16 p; tsock s = tcp_listen(&p); tclose(s); return p; }

/* ---- .dsk images for the tests: 40 tracks, 9 sectors of 512 bytes, IDs stored interleaved */
static const int ILV[9] = {0, 5, 1, 6, 2, 7, 3, 8, 4};
#define DSK_TRK (256 + 9 * 512)
#define DSK_LEN (256 + 40 * DSK_TRK)
static u8 dimg[DSK_LEN];
static int dFirst, dOff, dNextBlk, dNextEnt;
static u8 *dsk_sector(int track, int id) {
  for (int p = 0; p < 9; p++)
    if (dFirst + ILV[p] == id) return dimg + 256 + track * DSK_TRK + 256 + p * 512;
  return NULL;
}
static u8 *dsk_lsec(int L) { return dsk_sector(dOff + L / 9, dFirst + L % 9); }
static void dsk_new(int ext, int first, int off) {
  memset(dimg, 0xE5, sizeof dimg);
  memset(dimg, 0, 256);
  memcpy(dimg, ext ? "EXTENDED CPC DSK File\r\nDisk-Info\r\n" : "MV - CPCEMU Disk-File\r\nDisk-Info\r\n", 34);
  dimg[0x30] = 40; dimg[0x31] = 1;
  if (ext) for (int t = 0; t < 40; t++) dimg[0x34 + t] = DSK_TRK >> 8;
  else { dimg[0x32] = DSK_TRK & 0xFF; dimg[0x33] = DSK_TRK >> 8; }
  for (int t = 0; t < 40; t++) {
    u8 *ti = dimg + 256 + t * DSK_TRK;
    memset(ti, 0, 256);
    memcpy(ti, "Track-Info\r\n", 12);
    ti[0x10] = (u8)t; ti[0x14] = 2; ti[0x15] = 9; ti[0x16] = 0x4E; ti[0x17] = 0xE5;
    for (int p = 0; p < 9; p++) {
      u8 *si = ti + 0x18 + p * 8;
      si[0] = (u8)t; si[2] = (u8)(first + ILV[p]); si[3] = 2;
      if (ext) { si[6] = 0; si[7] = 2; }
      /* every sector starts with its track and ID, so sector reads can be checked */
      u8 *d = ti + 256 + p * 512;
      d[0] = (u8)t; d[1] = si[2];
    }
  }
  dFirst = first; dOff = off; dNextBlk = 2; dNextEnt = 0;
  for (int L = 0; L < 4; L++) memset(dsk_lsec(L), 0xE5, 512); /* empty directory */
}
static u8 pat(u32 i) { return (u8)(i * 7 + (i >> 8)); }
/* add a file (contents pat()) the way AMSDOS lays it out */
static void dsk_file(int user, const char *n11, u32 len, int sys) {
  u32 rec = (len + 127) / 128, done = 0;
  int nblk = (int)((len + 1023) / 1024), nent = nblk ? (nblk + 15) / 16 : 1;
  for (int x = 0; x < nent; x++) {
    int i = dNextEnt++;
    u8 *e = dsk_lsec(i / 16) + (i % 16) * 32;
    memset(e, 0, 32);
    e[0] = (u8)user;
    memcpy(e + 1, n11, 11);
    if (sys) e[10] |= 0x80;
    e[12] = (u8)x;
    e[15] = (u8)(rec - x * 128u > 128 ? 128 : rec - x * 128u);
    for (int b = 0; b < 16 && done < len; b++) {
      int blk = dNextBlk++;
      e[16 + b] = (u8)blk;
      for (int h = 0; h < 2; h++) {
        u8 *s = dsk_lsec(blk * 2 + h);
        for (int k = 0; k < 512; k++, done++) s[k] = done < len ? pat(done) : 0x1A;
      }
    }
  }
}
static void dsk_write(const char *path) {
  FILE *f = fopen(path, "wb");
  fwrite(dimg, 1, sizeof dimg, f);
  fclose(f);
}
static long file_size(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) return -1;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fclose(f);
  return n;
}
static void cd(const char *p) { sendcmd(0x4308, p, (int)strlen(p) + 1); }
static int open_f(u8 mode, const char *name) {
  u8 d[300]; d[0] = mode; strcpy((char *)d + 1, name);
  sendcmd(0x4301, d, (int)strlen(name) + 2);
  return rd(0xE804) == 0 ? rd(0xE803) : -rd(0xE804);
}
static u32 fsize(int fd) { u8 d[] = {(u8)fd}; sendcmd(0x4311, d, 1); return rd(0xE803) | rd(0xE804) << 8 | (u32)rd(0xE805) << 16; }
static u8 fclose_(int fd) { u8 d[] = {(u8)fd}; sendcmd(0x4304, d, 1); return rd(0xE803); }
/* read a whole file and compare it with pat() for 'len' bytes */
static int read_check(int fd, u32 len) {
  u32 pos = 0;
  while (pos < len) {
    u32 n = len - pos > 0x800 ? 0x800 : len - pos;
    u8 d[] = {(u8)fd, (u8)n, (u8)(n >> 8)};
    sendcmd(0x4302, d, 3);
    if (rd(0xE803)) return 0;
    for (u32 i = 0; i < n; i++)
      if (rd((u16)(0xE804 + i)) != pat(pos + i)) return 0;
    pos += n;
  }
  return 1;
}
static void write_pat(int fd, u32 len) {
  for (u32 pos = 0; pos < len;) {
    u32 n = len - pos > 250 ? 250 : len - pos;
    u8 d[260]; d[0] = (u8)fd;
    for (u32 i = 0; i < n; i++) d[1 + i] = pat(pos + i);
    sendcmd(0x4303, d, (int)n + 1);
    pos += n;
  }
}
/* list the current directory; returns the entries as "NAME    .EXT  nK|..." */
static int list_cwd(char *out, int max) {
  int n = 0;
  out[0] = 0;
  { u8 d[] = {0}; sendcmd(0x4325, d, 1); }
  for (int i = 0; i < 70; i++) {
    sendcmd(0x4306, NULL, 0);
    if (rd(0xE800) == 2) break;
    char e[20]; for (int k = 0; k < 17; k++) e[k] = (char)(rd((u16)(0xE803 + k)) & 0x7F); e[17] = 0;
    if ((int)(strlen(out) + 20) < max) { strcat(out, e); strcat(out, "|"); }
    n++;
  }
  return n;
}
static u8 sector(int write, int track, int id, const u8 *data) {
  u8 d[520]; d[0] = (u8)track; d[1] = (u8)id; d[2] = 0;
  if (write) memcpy(d + 3, data, 512);
  u8 p[530]; p[0] = 0; p[1] = write ? 0x0C : 0x0B; p[2] = 0x43; /* size byte unused, as the ROM sends it */
  memcpy(p + 3, d, write ? 515 : 3);
  m4send(p, write ? 518 : 6);
  return rd(0xE803);
}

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

  /* ---- sockets */
#ifdef _WIN32
  { WSADATA wd; WSAStartup(MAKEWORD(2, 2), &wd); }
#endif
  setNet(ctx, 1, "CPC", "", "");
  SI = rd16(0xFF06);
  CHECK(SI == 0xFE00, "socket table at &%04X", SI);
  {
    /* client: connect, send, receive, the other side closes */
    u16 lport;
    tsock srv = tcp_listen(&lport);
    int s = new_socket();
    CHECK(s >= 1 && s <= 4, "NETSOCKET -> socket %d", s);
    cmd_ip_port(0x4332, s, 127, 0, 0, 1, lport);
    CHECK(rd(0xE803) == 0, "NETCONNECT 127.0.0.1:%u", lport);
    tsock peer = accept(srv, NULL, NULL);
    u8 st = wait_status(s, 1, 3000);
    u16 base = (u16)(SI + s * 16);
    CHECK(st == 0 && rd(base + 7) == 127 && rd(base + 4) == 1 && rd16(base + 8) == lport,
          "connected (status %d), table shows %d.%d.%d.%d:%u", st, rd(base + 7), rd(base + 6), rd(base + 5), rd(base + 4), rd16(base + 8));
    net_send(s, "hello");
    CHECK(rd(0xE803) == 0, "NETSEND 5 bytes");
    char buf[64];
    int got = recv(peer, buf, sizeof buf - 1, 0);
    buf[got > 0 ? got : 0] = 0;
    CHECK(!strcmp(buf, "hello"), "the server received '%s'", buf);
    send(peer, "world!", 6, 0);
    u16 w = wait_rx(s, 6, 3000);
    CHECK(w == 6, "table shows %u bytes waiting", w);
    const char *r = net_recv(s, 256);
    CHECK(rd(0xE803) == 0 && rd16(0xE804) == 6 && !strcmp(r, "world!"), "NETRECV -> %u bytes '%s'", rd16(0xE804), r);
    CHECK(rx_of(s) == 0, "nothing waiting after the read");
    r = net_recv(s, 256);
    CHECK(rd(0xE803) == 0 && rd16(0xE804) == 0, "NETRECV with nothing waiting -> 0 bytes, no error");
    tclose(peer);
    st = wait_status(s, 0, 3000);
    CHECK(st == 3, "the server closed -> status %d", st);
    close_socket(s);
    CHECK(rd(0xE803) == 0 && st_of(s) == 0, "NETCLOSE");
    tclose(srv);

    /* a refused connection */
    s = new_socket();
    cmd_ip_port(0x4332, s, 127, 0, 0, 1, free_port());
    st = wait_status(s, 1, 8000);
    CHECK(st >= 0xF0, "connect to a closed port -> error status &%02X", st);
    close_socket(s);

    /* server: bind, listen, accept */
    u16 sport = free_port();
    s = new_socket();
    cmd_ip_port(0x4338, s, 0, 0, 0, 0, sport);
    CHECK(rd(0xE803) == 0, "NETBIND 0.0.0.0:%u", sport);
    { u8 d[] = {(u8)s}; sendcmd(0x4339, d, 1); }
    CHECK(rd(0xE803) == 0, "NETLISTEN");
    { u8 d[] = {(u8)s}; sendcmd(0x433A, d, 1); }
    CHECK(rd(0xE803) == 0 && st_of(s) == 4, "NETACCEPT -> status 4 (waiting)");
    tsock cl = tcp_connect(sport);
    st = wait_status(s, 4, 3000);
    base = (u16)(SI + s * 16);
    CHECK(st == 0 && rd(base + 7) == 127, "a client connected, from %d.%d.%d.%d", rd(base + 7), rd(base + 6), rd(base + 5), rd(base + 4));
    send(cl, "ping", 4, 0);
    wait_rx(s, 4, 3000);
    r = net_recv(s, 100);
    CHECK(!strcmp(r, "ping"), "server socket received '%s'", r);
    net_send(s, "pong");
    got = recv(cl, buf, sizeof buf - 1, 0);
    buf[got > 0 ? got : 0] = 0;
    CHECK(!strcmp(buf, "pong"), "the client received '%s'", buf);
    close_socket(s);
    tclose(cl);

    /* four sockets, as on the board */
    int ss[5], k;
    for (k = 0; k < 5; k++) ss[k] = new_socket();
    CHECK(ss[0] == 1 && ss[3] == 4 && ss[4] == 0xFF, "sockets 1..4, a fifth -> &FF");
    for (k = 0; k < 4; k++) close_socket(ss[k]);

    /* DNS: the result goes to entry 0 */
    { u8 d[] = "localhost"; sendcmd(0x4336, d, sizeof d); }
    CHECK(rd(0xE803) == 1, "NETHOSTIP localhost -> lookup started");
    st = wait_status(0, 5, 5000);
    CHECK(st == 0 && rd(SI + 7) == 127 && rd(SI + 4) == 1, "lookup -> %d.%d.%d.%d", rd(SI + 7), rd(SI + 6), rd(SI + 5), rd(SI + 4));
    { u8 d[] = "example.com"; sendcmd(0x4336, d, sizeof d); }
    st = wait_status(0, 5, 10000);
    CHECK(st == 0 && rd(SI + 7) != 0, "lookup example.com -> %d.%d.%d.%d", rd(SI + 7), rd(SI + 6), rd(SI + 5), rd(SI + 4));
    { u8 d[] = "no-such-host.invalid"; sendcmd(0x4336, d, sizeof d); }
    st = wait_status(0, 5, 10000);
    CHECK(st >= 0xF0, "lookup of a missing host -> error status &%02X", st);

    /* |HTTPMEM: download into the board, read back with C_COPYBUF */
    u8 hm[64];
    hm[0] = 0x00; hm[1] = 0x10; /* up to 4K */
    strcpy((char *)hm + 2, "example.com/");
    sendcmd(0x4328, hm, 2 + (int)strlen("example.com/") + 1);
    u16 hl = rd16(0xE803);
    CHECK(hl > 100, "HTTPGETMEM example.com -> %u bytes", hl);
    { u8 d[4] = {0, 0, 0x00, 0x02}; sendcmd(0x4329, d, 4); }
    char head[16];
    for (k = 0; k < 15; k++) head[k] = (char)(rd((u16)(0xE803 + k)) | 0x20);
    head[15] = 0;
    CHECK(!strncmp(head, "<!doctype html>", 15), "COPYBUF -> '%.15s...'", head);
    hm[0] = 100; hm[1] = 0;
    sendcmd(0x4328, hm, 2 + (int)strlen("example.com/") + 1);
    CHECK(rd16(0xE803) == 100, "HTTPGETMEM with size 100 -> %u bytes", rd16(0xE803));
    setNet(ctx, 0, "CPC", "", "");
    CHECK(new_socket() == 0xFF, "no sockets with WiFi off");
  }

  /* ---- .dsk images */
  {
    char p1[600], p2[600], p3[600], p4[600], list[2000];
    snprintf(p1, sizeof p1, "%s" PSEP "TEST.DSK", sd);
    snprintf(p2, sizeof p2, "%s" PSEP "TESTX.DSK", sd);
    snprintf(p3, sizeof p3, "%s" PSEP "NOTDSK.DSK", sd);
    snprintf(p4, sizeof p4, "%s" PSEP "BIGCOPY.BIN", sd);
    dsk_new(0, 0xC1, 0); /* Data format, standard .dsk */
    dsk_file(0, "HELLO   BAS", 300, 0);
    dsk_file(0, "BIG     BIN", 20000, 0); /* two directory entries */
    dsk_file(0, "SYS     BIN", 10, 1);    /* system file: hidden from CAT */
    dsk_file(1, "U1      TXT", 50, 0);    /* user 1 */
    dsk_write(p1);
    dsk_new(1, 0x41, 2); /* System format, extended .dsk */
    dsk_file(0, "GAME    BIN", 5000, 0);
    dsk_write(p2);
    { FILE *f = fopen(p3, "wb"); fputs("not a disc image", f); fclose(f); }

    cd("NOTDSK.DSK");
    CHECK(rd(0xE803) == 0xFF, "CD into a file that is not a .dsk -> FF");
    cd("HELLO.TXT");
    CHECK(rd(0xE803) == 0xFF, "CD into HELLO.TXT -> FF");
    CHECK(sector(0, 0, 0xC1, NULL) == 3, "READSECTOR outside a .dsk -> not ready");
    CHECK(open_f(1, "/TEST.DSK/BIG.BIN") == 1 && read_check(1, 20000), "a path through an image: /TEST.DSK/BIG.BIN");
    fclose_(1);
    cd("test.dsk");
    CHECK(rd(0xE803) == 0, "CD test.dsk");
    sendcmd(0x4313, NULL, 0);
    CHECK(!strcmp(rstr(0xE803), "/TEST.DSK"), "GETPATH = '%s'", rstr(0xE803));
    int n = list_cwd(list, sizeof list);
    printf("      %s\n", list);
    CHECK(n == 3 && strstr(list, "BIG     .BIN  20K") && strstr(list, "HELLO   .BAS   1K") && strstr(list, "U1      .TXT   1K") && !strstr(list, "SYS"),
          "CAT inside the image: %d files, system file hidden", n);
    int fd = open_f(1, "BIG.BIN");
    CHECK(fd == 1 && fsize(1) == 20096, "OPEN BIG.BIN -> size %u (157 records)", fsize(1));
    CHECK(read_check(1, 20000), "BIG.BIN contents across two directory entries");
    fclose_(1);
    fd = open_f(1, "hello");
    CHECK(fd == 1 && read_check(1, 300), "LOAD\"hello\" finds HELLO.BAS");
    fclose_(1);
    CHECK(open_f(1, "SYS.BIN") == 1 && read_check(1, 10), "a system file still opens");
    fclose_(1);
    CHECK(open_f(1, "U1.TXT") == 1 && read_check(1, 50), "a user 1 file opens");
    fclose_(1);
    CHECK(open_f(1, "NONE.BIN") == -4, "missing file inside the image -> FR_NO_FILE");

    /* sectors */
    CHECK(sector(0, 0, 0xC1, NULL) == 0 && rd(0xE804) == 0 && !memcmp("HELLO   BAS", (const char *)bank[3] + 0x2805, 11),
          "READSECTOR track 0 &C1 -> the directory");
    CHECK(sector(0, 17, 0xC6, NULL) == 0 && rd(0xE804 + 0) == 17 && rd(0xE804 + 1) == 0xC6, "READSECTOR track 17 &C6 (interleaved)");
    CHECK(sector(0, 17, 0x41, NULL) != 0, "READSECTOR of a missing sector ID -> error");
    u8 sd512[512];
    for (int i = 0; i < 512; i++) sd512[i] = (u8)(i ^ 0x5A);
    CHECK(sector(1, 39, 0xC9, sd512) == 0, "WRITESECTOR track 39 &C9");
    cd("..");
    cd("TEST.DSK"); /* read the image again from the host */
    CHECK(sector(0, 39, 0xC9, NULL) == 0 && rd(0xE804 + 5) == (5 ^ 0x5A) && rd(0xE804 + 511) == (u8)(511 ^ 0x5A) && rd(0xE804 + 300) == (u8)(300 ^ 0x5A),
          "the written sector is in the .dsk file");

    /* SAVE inside the image */
    fd = open_f(0x0A, "NEW.BIN");
    CHECK(fd == 2, "OPENOUT NEW.BIN inside the image -> fd %d", fd);
    write_pat(2, 3000);
    CHECK(fclose_(2) == 0, "CLOSE stores it in the image");
    CHECK(open_f(1, "NEW.BIN") == 1 && fsize(1) == 3072 && read_check(1, 3000), "NEW.BIN reads back (%u bytes)", fsize(1));
    fclose_(1);
    sendcmd(0x4309, NULL, 0);
    CHECK(strstr(rstr(0xE803), "152K free") != NULL, "FREE inside the image ->%s", rstr(0xE803));
    fd = open_f(0x0A, "NEW.BIN"); /* overwrite with a smaller file */
    write_pat(2, 100);
    fclose_(2);
    CHECK(open_f(1, "NEW.BIN") == 1 && fsize(1) == 128, "overwritten NEW.BIN is 128 bytes");
    fclose_(1);
    { u8 d[] = "REN.BIN\0NEW.BIN"; sendcmd(0x430F, d, sizeof d); }
    CHECK(rd(0xE803) == 0 && open_f(1, "REN.BIN") == 1 && open_f(3 | 0x80, "NEW.BIN") < 0, "RENAME NEW.BIN -> REN.BIN inside the image");
    fclose_(1);
    { u8 d[] = "REN.BIN"; sendcmd(0x430E, d, sizeof d); }
    CHECK(rd(0xE803) == 0 && open_f(1, "REN.BIN") == -4, "ERASE REN.BIN inside the image");
    { u8 d[] = "SUB"; sendcmd(0x4310, d, sizeof d); }
    CHECK(rd(0xE803) != 0, "MKDIR inside the image -> error");
    fd = open_f(0x0A, "HUGE.BIN");
    write_pat(2, 200000);
    CHECK(fclose_(2) == 7, "a file bigger than the disc -> FR_DENIED");
    CHECK(open_f(1, "HUGE.BIN") == -4, "and nothing is stored");
    { u8 d[] = "BIG.BIN\0/BIGCOPY.BIN"; sendcmd(0x432A, d, sizeof d); }
    CHECK(rd(0xE803) == 0 && file_size(p4) == 20096, "COPY BIG.BIN out of the image (%ld bytes)", file_size(p4));
    cd("..");
    sendcmd(0x4313, NULL, 0);
    CHECK(!strcmp(rstr(0xE803), "/"), "CD .. leaves the image ('%s')", rstr(0xE803));

    /* extended image, System format, and copying into it */
    { u8 d[] = "hello.txt\0TESTX.DSK"; sendcmd(0x432A, d, sizeof d); }
    CHECK(rd(0xE803) == 0, "COPY HELLO.TXT into TESTX.DSK");
    cd("TESTX.DSK");
    CHECK(rd(0xE803) == 0, "CD into an extended System-format image");
    CHECK(open_f(1, "GAME.BIN") == 1 && read_check(1, 5000), "GAME.BIN reads");
    fclose_(1);
    CHECK(open_f(1, "HELLO.TXT") == 1 && fsize(1) == 128, "HELLO.TXT is in the image");
    fclose_(1);
    CHECK(sector(0, 0, 0x41, NULL) == 0 && rd(0xE804) == 0 && rd(0xE805) == 0x41, "READSECTOR track 0 &41 (reserved track)");
    cd("/");

    /* |DSKX */
    { u8 d[] = "DSKOUT\0TEST.DSK"; sendcmd(0x4330, d, sizeof d); } /* as the ROM sends it: folder, then image */
    CHECK(rd(0xE803) != 0 && strstr(rstr(0xE804), "4 files extracted"), "DSKX -> %s", rstr(0xE804));
    char o1[600], o2[600];
    snprintf(o1, sizeof o1, "%s" PSEP "DSKOUT" PSEP "BIG.BIN", sd);
    CHECK(file_size(o1) == 20096, "DSKX wrote BIG.BIN (%ld bytes)", file_size(o1));
    static const char *outs_[] = {"BIG.BIN", "HELLO.BAS", "SYS.BIN", "U1.TXT"};
    for (int i = 0; i < 4; i++) { snprintf(o2, sizeof o2, "%s" PSEP "DSKOUT" PSEP "%s", sd, outs_[i]); RM_FILE(o2); }
    snprintf(o2, sizeof o2, "%s" PSEP "DSKOUT", sd);
    RM_DIR(o2);

    /* a hard reset leaves the image */
    cd("TEST.DSK");
    (*(mReset *)(machine + O.reset))(machine, 1);
    sendcmd(0x4313, NULL, 0);
    CHECK(!strcmp(rstr(0xE803), "/"), "hard reset -> root");
    RM_FILE(p1); RM_FILE(p2); RM_FILE(p3); RM_FILE(p4);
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
