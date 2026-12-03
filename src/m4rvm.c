/*
 * m4rvm.c - M4 Board (Duke / spinpoint.org) emulation for Retro Virtual Machine 2.x (Amstrad CPC)
 * Builds as m4rvm.dll on Windows (MSVC) and as m4rvm.so on Linux (gcc).
 *
 * RVM devices chain the emulator's C hooks: each device saves the previous handler and
 * installs its own. This library hooks:
 *   z80->outF          : I/O writes. &FExx = M4 data port, &FCxx = M4 "kick" (execute command)
 *   machine->mapper    : after RVM maps memory, map the M4 ROM at &C000 when its slot is selected
 *   machine->reset     : power-on reloads the ROM image and closes files
 *
 * The M4 ROM reads the board's replies from its own ROM space (response at &E800, config at
 * &F400), so the ROM image lives in a writable 16K buffer that the mapper points bank 3 at.
 * The SD card is a folder on the host. With WiFi on, the board uses the host's internet
 * connection: |HTTPGET and |HTTPMEM download through WinINet (Windows) or libcurl (Linux),
 * and the socket API (C_NETSOCKET ... C_NETACCEPT, C_NETHOSTIP) maps onto host TCP sockets.
 *
 * Sockets: as on the real board, socket 1..4 are TCP sockets and entry 0 of the socket table
 * reports DNS lookups. The table (16 bytes per socket at &FE00 in the M4 ROM space) is what
 * CPC programs poll while they wait, often without sending any command, so the board updates
 * it on its own: from the Z80 OUT hook (the CPC firmware scans the keyboard with OUTs 50 times
 * a second), at most once per millisecond, and before every command. DNS lookups run on a
 * worker thread so a slow lookup does not freeze the emulator.
 *
 * Paths are UTF-8 everywhere in the board logic; the "host" section below is the only
 * platform-specific code (files, folders, sockets, HTTP, the host's IP address).
 */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <wininet.h>
#pragma comment(lib, "wininet.lib")
#pragma comment(lib, "ws2_32.lib")
#define EXPORT __declspec(dllexport)
#define SEP '\\'
#define ROOT_MIN 3 /* keep the separator of "C:\" */
#define ci_cmp _stricmp
#define ci_ncmp _strnicmp
#else
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <dirent.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <dlfcn.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <netdb.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <poll.h>
#include <pthread.h>
#include <strings.h>
#define EXPORT __attribute__((visibility("default")))
#define SEP '/'
#define ROOT_MIN 1 /* keep "/" */
#define ci_cmp strcasecmp
#define ci_ncmp strncasecmp
#endif
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <time.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

typedef void (*z80out)(void *z, u16 port, u8 v);
typedef void (*mAction)(void *m);
typedef void (*mReset)(void *m, u32 hard);

#define NAMELEN 512  /* one file name, UTF-8 */
#define PATHLEN 2048 /* a full host path, UTF-8 */

/* Offsets inside the M4 ROM (ROM is mapped at &C000) */
#define ROM_RESPONSE 0x2800 /* &E800 */
#define ROM_CONFIG   0x3400 /* &F400 */
#define ROM_SOCKINFO 0x3E00 /* &FE00 */
#define RESP_LIMIT   (ROM_CONFIG - ROM_RESPONSE) /* 0xC00 */

/* M4 commands (m4cmds.i) */
enum {
  C_OPEN = 0x4301, C_READ, C_WRITE, C_CLOSE, C_SEEK, C_READDIR, C_EOF, C_CD, C_FREE, C_FTELL,
  C_READSECTOR, C_WRITESECTOR, C_FORMATTRACK, C_ERASEFILE, C_RENAME, C_MAKEDIR, C_FSIZE, C_READ2,
  C_GETPATH, C_SDREAD, C_SDWRITE, C_FSTAT, C_SNAFLAT, C_ROMSOFF, C_NMIOFF, C_RAMDISOFF, C_WRITE2,
  C_NMI = 0x431D,
  C_HTTPGET = 0x4320, C_SETNETWORK, C_M4OFF, C_NETSTAT, C_TIME, C_DIRSETARGS, C_VERSION, C_UPGRADE,
  C_HTTPGETMEM, C_COPYBUF, C_COPYFILE, C_ROMSUPDATE, C_ROMLIST, C_CMDRBTRUN, C_CTRBOOT, C_CTRUPLOAD,
  C_DSKEXT, C_NETSOCKET, C_NETCONNECT, C_NETCLOSE, C_NETSEND, C_NETRECV, C_NETHOSTIP, C_NETRSSI,
  C_NETBIND, C_NETLISTEN, C_NETACCEPT, C_GETNETWORK, C_WIFIPOW, C_ROMLOW,
  C_ROMCP = 0x43FC, C_ROMWRITE = 0x43FD, C_CONFIG = 0x43FE
};

/* FatFs result codes, as the M4 ROM expects them */
enum { FR_OK = 0, FR_DISK_ERR, FR_INT_ERR, FR_NOT_READY, FR_NO_FILE, FR_NO_PATH, FR_INVALID_NAME,
       FR_DENIED, FR_EXIST, FR_INVALID_OBJECT, FR_WRITE_PROTECTED, FR_TOO_MANY_OPEN_FILES = 18,
       FR_INVALID_PARAMETER = 19 };
#define FA_READ 1
#define FA_WRITE 2
#define FA_CREATE_NEW 4
#define FA_CREATE_ALWAYS 8
#define FA_OPEN_ALWAYS 0x10
#define FA_OPEN_APPEND 0x30
#define FA_REALMODE 0x80

#define MAX_FD 13 /* 1 = amsdos read, 2 = amsdos write, 3..12 = real mode */

/* ================================================================== host */
/* One directory entry or file status */
typedef struct {
  char name[NAMELEN]; /* host name, UTF-8 */
  char alt[14];       /* the host's own 8.3 alias (Windows), or "" */
  int isdir, readonly, hidden, system, archive;
  u64 size;
} hostEnt;

/* How to open a file */
enum { D_EXISTING, D_ALWAYS, D_CREATE, D_NEW };

typedef intptr_t hfile; /* 0 = no file */

/* Where a download goes: a file (created when the first data arrives, or empty at the end),
   or a memory buffer of 'cap' bytes (data beyond it is dropped) */
typedef struct { const char *path; hfile f; u8 *mem; u32 cap; u32 total; int failed; } sink;
static int sink_put(sink *k, const void *p, u32 n);
static int sink_finish(sink *k);

typedef intptr_t hsock; /* a host TCP socket */
#define NO_SOCK ((hsock)-1)
static void dns_work(void *job); /* runs a DNS lookup (on a worker thread) */

/* The name as the CPC can show it: ASCII, each other character becomes '_' */
static void to_cpc(const char *s, char *out, int n) {
  int l = 0;
  const u8 *p = (const u8 *)s;
  while (*p && l < n - 1) {
    if (*p < 0x80) { out[l++] = (char)*p++; continue; }
    out[l++] = '_';
    p++;
    while ((*p & 0xC0) == 0x80) p++;
  }
  out[l] = 0;
}

static void join(char *out, const char *dir, const char *name) {
  if (name[0]) snprintf(out, PATHLEN, "%s%c%s", dir, SEP, name);
  else snprintf(out, PATHLEN, "%s", dir);
}

#ifdef _WIN32
static void to_w(const char *s, WCHAR *w, int n) {
  if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n))
    MultiByteToWideChar(CP_ACP, 0, s, -1, w, n);
}
static void from_w(const WCHAR *w, char *s, int n) {
  if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL)) s[0] = 0;
}

static int win_to_fr(DWORD e) {
  switch (e) {
  case ERROR_FILE_NOT_FOUND: return FR_NO_FILE;
  case ERROR_PATH_NOT_FOUND: return FR_NO_PATH;
  case ERROR_INVALID_NAME: return FR_INVALID_NAME;
  case ERROR_ACCESS_DENIED: case ERROR_SHARING_VIOLATION: return FR_DENIED;
  case ERROR_FILE_EXISTS: case ERROR_ALREADY_EXISTS: return FR_EXIST;
  case ERROR_WRITE_PROTECT: return FR_WRITE_PROTECTED;
  case ERROR_TOO_MANY_OPEN_FILES: return FR_TOO_MANY_OPEN_FILES;
  default: return FR_DISK_ERR;
  }
}

typedef struct { HANDLE h; WIN32_FIND_DATAW fd; int first; } hostDir;

static hostDir *hd_open(const char *dir) {
  WCHAR pat[PATHLEN + 4];
  to_w(dir, pat, PATHLEN);
  wcscat(pat, L"\\*");
  hostDir *d = (hostDir *)calloc(1, sizeof *d);
  if (!d) return NULL;
  d->h = FindFirstFileW(pat, &d->fd);
  if (d->h == INVALID_HANDLE_VALUE) { free(d); return NULL; }
  d->first = 1;
  return d;
}
static int hd_next(hostDir *d, hostEnt *e) {
  for (;;) {
    if (!d->first && !FindNextFileW(d->h, &d->fd)) return 0;
    d->first = 0;
    const WIN32_FIND_DATAW *f = &d->fd;
    if (!wcscmp(f->cFileName, L".") || !wcscmp(f->cFileName, L"..")) continue;
    memset(e, 0, sizeof *e);
    from_w(f->cFileName, e->name, sizeof e->name);
    from_w(f->cAlternateFileName, e->alt, sizeof e->alt);
    DWORD a = f->dwFileAttributes;
    e->isdir = (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
    e->readonly = (a & FILE_ATTRIBUTE_READONLY) != 0;
    e->hidden = (a & FILE_ATTRIBUTE_HIDDEN) != 0;
    e->system = (a & FILE_ATTRIBUTE_SYSTEM) != 0;
    e->archive = (a & FILE_ATTRIBUTE_ARCHIVE) != 0;
    e->size = (u64)f->nFileSizeHigh << 32 | f->nFileSizeLow;
    return 1;
  }
}
static void hd_close(hostDir *d) {
  if (d) { FindClose(d->h); free(d); }
}

static hfile hf_open(const char *path, int rd, int wr, int disp, int *fr) {
  static const DWORD how[] = {OPEN_EXISTING, OPEN_ALWAYS, CREATE_ALWAYS, CREATE_NEW};
  WCHAR w[PATHLEN];
  to_w(path, w, PATHLEN);
  HANDLE h = CreateFileW(w, (rd ? GENERIC_READ : 0) | (wr ? GENERIC_WRITE : 0), FILE_SHARE_READ | FILE_SHARE_WRITE,
                         NULL, how[disp], FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) {
    if (fr) *fr = win_to_fr(GetLastError());
    return 0;
  }
  return (hfile)h;
}
static int hf_read(hfile f, void *buf, u32 n, u32 *got) {
  DWORD g = 0;
  BOOL ok = ReadFile((HANDLE)f, buf, n, &g, NULL);
  *got = g;
  return ok;
}
static int hf_write(hfile f, const void *buf, u32 n) {
  DWORD put = 0;
  return WriteFile((HANDLE)f, buf, n, &put, NULL) && put == n;
}
static int hf_seek(hfile f, u64 pos) {
  LARGE_INTEGER li;
  li.QuadPart = (LONGLONG)pos;
  return SetFilePointerEx((HANDLE)f, li, NULL, FILE_BEGIN) != 0;
}
static void hf_seek_end(hfile f) {
  LARGE_INTEGER z = {0};
  SetFilePointerEx((HANDLE)f, z, NULL, FILE_END);
}
static u64 hf_tell(hfile f) {
  LARGE_INTEGER z = {0}, p = {0};
  SetFilePointerEx((HANDLE)f, z, &p, FILE_CURRENT);
  return (u64)p.QuadPart;
}
static u64 hf_size(hfile f) {
  LARGE_INTEGER s = {0};
  GetFileSizeEx((HANDLE)f, &s);
  return (u64)s.QuadPart;
}
static void hf_close(hfile f) { CloseHandle((HANDLE)f); }

static int host_mkdir(const char *p) {
  WCHAR w[PATHLEN];
  to_w(p, w, PATHLEN);
  return CreateDirectoryW(w, NULL) ? FR_OK : win_to_fr(GetLastError());
}
static int host_remove(const char *p, int isdir) {
  WCHAR w[PATHLEN];
  to_w(p, w, PATHLEN);
  return (isdir ? RemoveDirectoryW(w) : DeleteFileW(w)) ? FR_OK : win_to_fr(GetLastError());
}
static int host_rename(const char *from, const char *to) {
  WCHAR a[PATHLEN], b[PATHLEN];
  to_w(from, a, PATHLEN);
  to_w(to, b, PATHLEN);
  return MoveFileW(a, b) ? FR_OK : win_to_fr(GetLastError());
}
static int host_copy(const char *from, const char *to) {
  WCHAR a[PATHLEN], b[PATHLEN];
  to_w(from, a, PATHLEN);
  to_w(to, b, PATHLEN);
  return CopyFileW(a, b, FALSE) ? FR_OK : win_to_fr(GetLastError());
}
static int host_isdir(const char *p) {
  WCHAR w[PATHLEN];
  to_w(p, w, PATHLEN);
  DWORD a = GetFileAttributesW(w);
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
/* Size, attributes and the DOS date/time of a file */
static int host_stat(const char *p, hostEnt *e, u16 *fdate, u16 *ftime) {
  WCHAR w[PATHLEN];
  WIN32_FILE_ATTRIBUTE_DATA fa;
  to_w(p, w, PATHLEN);
  if (!GetFileAttributesExW(w, GetFileExInfoStandard, &fa)) return 0;
  memset(e, 0, sizeof *e);
  DWORD a = fa.dwFileAttributes;
  e->isdir = (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
  e->readonly = (a & FILE_ATTRIBUTE_READONLY) != 0;
  e->hidden = (a & FILE_ATTRIBUTE_HIDDEN) != 0;
  e->system = (a & FILE_ATTRIBUTE_SYSTEM) != 0;
  e->archive = (a & FILE_ATTRIBUTE_ARCHIVE) != 0;
  e->size = (u64)fa.nFileSizeHigh << 32 | fa.nFileSizeLow;
  FILETIME lt;
  WORD d = 0, t = 0;
  FileTimeToLocalFileTime(&fa.ftLastWriteTime, &lt);
  FileTimeToDosDateTime(&lt, &d, &t);
  *fdate = d;
  *ftime = t;
  return 1;
}
static u64 host_free(const char *p) {
  WCHAR w[PATHLEN];
  ULARGE_INTEGER fb;
  to_w(p, w, PATHLEN);
  return GetDiskFreeSpaceExW(w, &fb, NULL, NULL) ? fb.QuadPart : 0;
}
static FILE *host_fopen(const char *p, const char *mode) {
  WCHAR w[PATHLEN], m[8];
  to_w(p, w, PATHLEN);
  to_w(mode, m, 8);
  return _wfopen(w, m);
}

static int g_wsa;
static int net_init(void) {
  if (!g_wsa) { WSADATA wd; g_wsa = WSAStartup(MAKEWORD(2, 2), &wd) == 0 ? 1 : -1; }
  return g_wsa > 0;
}

/* First non-loopback IPv4 address of the host, as stored bytes a.b.c.d */
static u32 host_ipv4(void) {
  if (!net_init()) return 0;
  char host[256];
  if (gethostname(host, sizeof host)) return 0;
  struct addrinfo hints = {0}, *res = NULL, *a;
  hints.ai_family = AF_INET;
  if (getaddrinfo(host, NULL, &hints, &res)) return 0;
  u32 ip = 0;
  for (a = res; a; a = a->ai_next) {
    u32 v = ((struct sockaddr_in *)a->ai_addr)->sin_addr.s_addr;
    if ((v & 0xFF) != 127) { ip = v; break; }
  }
  freeaddrinfo(res);
  return ip;
}

/* Download http(s)://host:port/path into 'k'. Returns NULL, or the error to show. */
static const char *host_http_get(const char *host, int port, int secure, const char *path, sink *k,
                                 char *msg, int msgLen) {
  DWORD status = 0, got, sl = sizeof status;
  const char *err = NULL;
  HINTERNET inet = InternetOpenA("M4Board/2.0 (RetroVirtualMachine)", INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0);
  HINTERNET con = NULL, req = NULL;
  DWORD timeout = 10000;
  if (inet) {
    InternetSetOptionA(inet, INTERNET_OPTION_CONNECT_TIMEOUT, &timeout, sizeof timeout);
    InternetSetOptionA(inet, INTERNET_OPTION_RECEIVE_TIMEOUT, &timeout, sizeof timeout);
    con = InternetConnectA(inet, host, (INTERNET_PORT)port, NULL, NULL, INTERNET_SERVICE_HTTP, 0, 0);
  }
  if (con) req = HttpOpenRequestA(con, "GET", path, NULL, NULL, NULL,
                                  INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE | (secure ? INTERNET_FLAG_SECURE : 0), 0);
  if (!req || !HttpSendRequestA(req, NULL, 0, NULL, 0)) err = "Could not connect to host.";
  else if (HttpQueryInfoA(req, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &status, &sl, NULL) && status >= 400) {
    snprintf(msg, msgLen, "Server error %lu.", (unsigned long)status);
    err = msg;
  } else {
    u8 buf[16384];
    while (InternetReadFile(req, buf, sizeof buf, &got) && got)
      if (!sink_put(k, buf, got)) break;
    if (!sink_finish(k)) err = "Cannot create file.";
  }
  if (req) InternetCloseHandle(req);
  if (con) InternetCloseHandle(con);
  if (inet) InternetCloseHandle(inet);
  return err;
}

/* sockets */
#define SOCK(s) ((SOCKET)(s))
#define SEND_FLAGS 0
#define MEMBAR() MemoryBarrier()
static int ns_wouldblock(void) {
  int e = WSAGetLastError();
  return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS || e == WSAEALREADY;
}
static void ns_nonblock(hsock s) {
  u_long one = 1;
  ioctlsocket(SOCK(s), FIONBIO, &one);
}
static void ns_close(hsock s) { closesocket(SOCK(s)); }
static u32 ns_pending(hsock s) {
  u_long v = 0;
  return ioctlsocket(SOCK(s), FIONREAD, &v) == 0 ? (u32)v : 0;
}
/* Readable / writable / failed, without waiting (a failed connect shows in the except set) */
static void ns_poll(hsock s, int *rd, int *wr, int *ex) {
  fd_set r, w, e;
  struct timeval tv = {0, 0};
  FD_ZERO(&r); FD_ZERO(&w); FD_ZERO(&e);
  FD_SET(SOCK(s), &r); FD_SET(SOCK(s), &w); FD_SET(SOCK(s), &e);
  *rd = *wr = *ex = 0;
  if (select(0, &r, &w, &e, &tv) > 0) {
    *rd = FD_ISSET(SOCK(s), &r) != 0;
    *wr = FD_ISSET(SOCK(s), &w) != 0;
    *ex = FD_ISSET(SOCK(s), &e) != 0;
  }
}
static u64 now_ms(void) { return GetTickCount64(); }
static DWORD WINAPI dns_thread(LPVOID p) { dns_work(p); return 0; }
static int start_dns(void *job) {
  HANDLE h = CreateThread(NULL, 0, dns_thread, job, 0, NULL);
  if (!h) return 0;
  CloseHandle(h);
  return 1;
}

#else /* ------------------------------------------------------------ POSIX */
static int errno_to_fr(int e) {
  switch (e) {
  case ENOENT: return FR_NO_FILE;
  case ENOTDIR: return FR_NO_PATH;
  case ENAMETOOLONG: case EINVAL: return FR_INVALID_NAME;
  case EACCES: case EPERM: case EISDIR: case EBUSY: case ENOTEMPTY: return FR_DENIED;
  case EEXIST: return FR_EXIST;
  case EROFS: return FR_WRITE_PROTECTED;
  case EMFILE: case ENFILE: return FR_TOO_MANY_OPEN_FILES;
  default: return FR_DISK_ERR;
  }
}

typedef struct { DIR *d; char path[PATHLEN]; } hostDir;

static void fill_ent(hostEnt *e, const char *full, const struct stat *st) {
  e->isdir = S_ISDIR(st->st_mode);
  e->readonly = access(full, W_OK) != 0;
  e->archive = !e->isdir;
  e->size = (u64)st->st_size;
}

static hostDir *hd_open(const char *dir) {
  DIR *dd = opendir(dir);
  if (!dd) return NULL;
  hostDir *d = (hostDir *)calloc(1, sizeof *d);
  if (!d) { closedir(dd); return NULL; }
  d->d = dd;
  snprintf(d->path, sizeof d->path, "%s", dir);
  return d;
}
static int hd_next(hostDir *d, hostEnt *e) {
  struct dirent *de;
  while ((de = readdir(d->d)) != NULL) {
    if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
    memset(e, 0, sizeof *e);
    snprintf(e->name, sizeof e->name, "%s", de->d_name);
    e->hidden = de->d_name[0] == '.';
    char full[PATHLEN];
    join(full, d->path, de->d_name);
    struct stat st;
    if (stat(full, &st) == 0) fill_ent(e, full, &st); /* follows symlinks; a broken link lists as an empty file */
    return 1;
  }
  return 0;
}
static void hd_close(hostDir *d) {
  if (d) { closedir(d->d); free(d); }
}

static hfile hf_open(const char *path, int rd, int wr, int disp, int *fr) {
  static const int how[] = {0, O_CREAT, O_CREAT | O_TRUNC, O_CREAT | O_EXCL};
  int fl = rd && wr ? O_RDWR : wr ? O_WRONLY : O_RDONLY;
  int fd = open(path, fl | how[disp] | O_CLOEXEC, 0666);
  if (fd < 0) {
    if (fr) *fr = errno_to_fr(errno);
    return 0;
  }
  return (hfile)fd + 1;
}
#define FD(f) ((int)((f) - 1))
static int hf_read(hfile f, void *buf, u32 n, u32 *got) {
  u32 total = 0;
  while (total < n) {
    ssize_t r = read(FD(f), (u8 *)buf + total, n - total);
    if (r < 0 && errno == EINTR) continue;
    if (r < 0) { *got = total; return 0; }
    if (r == 0) break;
    total += (u32)r;
  }
  *got = total;
  return 1;
}
static int hf_write(hfile f, const void *buf, u32 n) {
  u32 total = 0;
  while (total < n) {
    ssize_t r = write(FD(f), (const u8 *)buf + total, n - total);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return 0;
    total += (u32)r;
  }
  return 1;
}
static int hf_seek(hfile f, u64 pos) { return lseek(FD(f), (off_t)pos, SEEK_SET) >= 0; }
static void hf_seek_end(hfile f) { lseek(FD(f), 0, SEEK_END); }
static u64 hf_tell(hfile f) {
  off_t p = lseek(FD(f), 0, SEEK_CUR);
  return p < 0 ? 0 : (u64)p;
}
static u64 hf_size(hfile f) {
  struct stat st;
  return fstat(FD(f), &st) == 0 ? (u64)st.st_size : 0;
}
static void hf_close(hfile f) { close(FD(f)); }

static int host_mkdir(const char *p) { return mkdir(p, 0777) == 0 ? FR_OK : errno_to_fr(errno); }
static int host_remove(const char *p, int isdir) {
  return (isdir ? rmdir(p) : unlink(p)) == 0 ? FR_OK : errno_to_fr(errno);
}
static int host_rename(const char *from, const char *to) {
  struct stat st;
  if (lstat(to, &st) == 0) return FR_EXIST; /* as FatFs (and Windows): never replace */
  return rename(from, to) == 0 ? FR_OK : errno_to_fr(errno);
}
static int host_copy(const char *from, const char *to) {
  int r = FR_OK;
  hfile a = hf_open(from, 1, 0, D_EXISTING, &r);
  if (!a) return r;
  hfile b = hf_open(to, 0, 1, D_CREATE, &r);
  if (!b) { hf_close(a); return r; }
  u8 buf[65536];
  u32 got;
  while (r == FR_OK && hf_read(a, buf, sizeof buf, &got) && got)
    if (!hf_write(b, buf, got)) r = FR_DISK_ERR;
  hf_close(a);
  hf_close(b);
  return r;
}
static int host_isdir(const char *p) {
  struct stat st;
  return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}
static int host_stat(const char *p, hostEnt *e, u16 *fdate, u16 *ftime) {
  struct stat st;
  if (stat(p, &st) != 0) return 0;
  memset(e, 0, sizeof *e);
  fill_ent(e, p, &st);
  struct tm tm;
  time_t t = st.st_mtime;
  localtime_r(&t, &tm);
  int y = tm.tm_year + 1900 - 1980;
  if (y < 0) y = 0;
  *fdate = (u16)(y << 9 | (tm.tm_mon + 1) << 5 | tm.tm_mday);
  *ftime = (u16)(tm.tm_hour << 11 | tm.tm_min << 5 | tm.tm_sec / 2);
  return 1;
}
static u64 host_free(const char *p) {
  struct statvfs v;
  return statvfs(p, &v) == 0 ? (u64)v.f_bavail * v.f_frsize : 0;
}
static FILE *host_fopen(const char *p, const char *mode) { return fopen(p, mode); }

static u32 host_ipv4(void) {
  struct ifaddrs *list, *a;
  u32 ip = 0;
  if (getifaddrs(&list)) return 0;
  for (a = list; a && !ip; a = a->ifa_next)
    if (a->ifa_addr && a->ifa_addr->sa_family == AF_INET && (a->ifa_flags & IFF_UP) && !(a->ifa_flags & IFF_LOOPBACK))
      ip = ((struct sockaddr_in *)a->ifa_addr)->sin_addr.s_addr;
  freeifaddrs(list);
  return ip;
}

/* libcurl, loaded when first needed so the library has no hard dependency on it */
#define CURLOPT_WRITEDATA 10001
#define CURLOPT_URL 10002
#define CURLOPT_USERAGENT 10018
#define CURLOPT_WRITEFUNCTION 20011
#define CURLOPT_LOW_SPEED_LIMIT 19
#define CURLOPT_LOW_SPEED_TIME 20
#define CURLOPT_FOLLOWLOCATION 52
#define CURLOPT_MAXREDIRS 68
#define CURLOPT_CONNECTTIMEOUT 78
#define CURLOPT_NOSIGNAL 99
#define CURLINFO_RESPONSE_CODE 0x200002
static struct {
  int tried;
  void *(*init)(void);
  int (*setopt)(void *, int, ...);
  int (*perform)(void *);
  int (*getinfo)(void *, int, ...);
  void (*cleanup)(void *);
} g_curl;

static int curl_load(void) {
  static const char *names[] = {"libcurl.so.4", "libcurl-gnutls.so.4", "libcurl-nss.so.4", "libcurl.so"};
  if (g_curl.tried) return g_curl.init != NULL;
  g_curl.tried = 1;
  void *h = NULL;
  for (int i = 0; i < 4 && !h; i++) h = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
  if (!h) return 0;
  *(void **)&g_curl.init = dlsym(h, "curl_easy_init");
  *(void **)&g_curl.setopt = dlsym(h, "curl_easy_setopt");
  *(void **)&g_curl.perform = dlsym(h, "curl_easy_perform");
  *(void **)&g_curl.getinfo = dlsym(h, "curl_easy_getinfo");
  *(void **)&g_curl.cleanup = dlsym(h, "curl_easy_cleanup");
  if (!g_curl.setopt || !g_curl.perform || !g_curl.getinfo || !g_curl.cleanup) g_curl.init = NULL;
  return g_curl.init != NULL;
}

typedef struct { void *curl; sink *k; } download;

static size_t dl_write(char *p, size_t sz, size_t n, void *ud) {
  download *d = (download *)ud;
  size_t len = sz * n;
  long code = 0;
  g_curl.getinfo(d->curl, CURLINFO_RESPONSE_CODE, &code);
  if (code >= 300) return len; /* body of a redirect or an error page: not saved */
  return sink_put(d->k, p, (u32)len) ? len : 0;
}

static const char *host_http_get(const char *host, int port, int secure, const char *path, sink *k,
                                 char *msg, int msgLen) {
  if (!curl_load()) return "HTTP needs libcurl on this PC.";
  download d = {0};
  d.k = k;
  d.curl = g_curl.init();
  if (!d.curl) return "Could not connect to host.";
  char url[1400];
  snprintf(url, sizeof url, "%s://%s:%d%s", secure ? "https" : "http", host, port, path);
  g_curl.setopt(d.curl, CURLOPT_URL, url);
  g_curl.setopt(d.curl, CURLOPT_USERAGENT, "M4Board/2.0 (RetroVirtualMachine)");
  g_curl.setopt(d.curl, CURLOPT_WRITEFUNCTION, dl_write);
  g_curl.setopt(d.curl, CURLOPT_WRITEDATA, &d);
  g_curl.setopt(d.curl, CURLOPT_FOLLOWLOCATION, 1L); /* as WinINet does */
  g_curl.setopt(d.curl, CURLOPT_MAXREDIRS, 10L);
  g_curl.setopt(d.curl, CURLOPT_CONNECTTIMEOUT, 10L);
  g_curl.setopt(d.curl, CURLOPT_LOW_SPEED_LIMIT, 1L); /* give up after 10 s without data */
  g_curl.setopt(d.curl, CURLOPT_LOW_SPEED_TIME, 10L);
  g_curl.setopt(d.curl, CURLOPT_NOSIGNAL, 1L);
  int rc = g_curl.perform(d.curl);
  long code = 0;
  g_curl.getinfo(d.curl, CURLINFO_RESPONSE_CODE, &code);
  g_curl.cleanup(d.curl);
  const char *err = NULL;
  if (k->failed) err = "Cannot create file.";
  else if (rc != 0) err = "Could not connect to host.";
  else if (code >= 400) {
    snprintf(msg, msgLen, "Server error %ld.", code);
    err = msg;
  }
  if (!sink_finish(k) && !err) err = "Cannot create file."; /* an empty reply still creates the file */
  return err;
}

/* sockets */
#define SOCK(s) ((int)(s))
#define SEND_FLAGS MSG_NOSIGNAL
#define MEMBAR() __sync_synchronize()
static int net_init(void) { return 1; }
static int ns_wouldblock(void) {
  return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS || errno == EALREADY || errno == EINTR;
}
static void ns_nonblock(hsock s) {
  fcntl(SOCK(s), F_SETFL, fcntl(SOCK(s), F_GETFL) | O_NONBLOCK);
  fcntl(SOCK(s), F_SETFD, FD_CLOEXEC);
}
static void ns_close(hsock s) { close(SOCK(s)); }
static u32 ns_pending(hsock s) {
  int v = 0;
  return ioctl(SOCK(s), FIONREAD, &v) == 0 && v > 0 ? (u32)v : 0;
}
/* Readable / writable / failed, without waiting */
static void ns_poll(hsock s, int *rd, int *wr, int *ex) {
  struct pollfd p = {SOCK(s), POLLIN | POLLOUT, 0};
  *rd = *wr = *ex = 0;
  if (poll(&p, 1, 0) > 0) {
    *rd = (p.revents & (POLLIN | POLLHUP)) != 0;
    *wr = (p.revents & POLLOUT) != 0;
    *ex = (p.revents & POLLERR) != 0;
  }
}
static u64 now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (u64)t.tv_sec * 1000 + (u64)t.tv_nsec / 1000000;
}
static void *dns_thread(void *p) { dns_work(p); return NULL; }
static int start_dns(void *job) {
  pthread_t t;
  pthread_attr_t a;
  pthread_attr_init(&a);
  pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
  int ok = pthread_create(&t, &a, dns_thread, job) == 0;
  pthread_attr_destroy(&a);
  return ok;
}
#endif

/* ------------------------------------------------------------------ host: shared */
static int sink_put(sink *k, const void *p, u32 n) {
  if (k->mem) { /* memory: keep what fits */
    u32 room = k->cap - k->total;
    if (n > room) n = room;
    memcpy(k->mem + k->total, p, n);
    k->total += n;
    return 1;
  }
  if (!k->f && !(k->f = hf_open(k->path, 0, 1, D_CREATE, NULL))) { k->failed = 1; return 0; }
  if (!hf_write(k->f, p, n)) { k->failed = 1; return 0; }
  k->total += n;
  return 1;
}
/* Close the file (creating it empty if no data came); returns 0 if it could not be written */
static int sink_finish(sink *k) {
  if (k->mem) return 1;
  if (!k->f && !k->failed && !(k->f = hf_open(k->path, 0, 1, D_CREATE, NULL))) k->failed = 1;
  if (k->f) { hf_close(k->f); k->f = 0; }
  return !k->failed;
}

static hsock ns_tcp(void) {
  if (!net_init()) return NO_SOCK;
  hsock s = (hsock)socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == NO_SOCK) return NO_SOCK;
  ns_nonblock(s);
  int one = 1;
  setsockopt(SOCK(s), IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
  return s;
}
static void addr_of(struct sockaddr_in *a, const u8 ip[4], u16 port) {
  memset(a, 0, sizeof *a);
  a->sin_family = AF_INET;
  memcpy(&a->sin_addr.s_addr, ip, 4);
  a->sin_port = htons(port);
}
/* 1 = connected, 0 = in progress, -1 = failed. ip is in network order. */
static int ns_connect(hsock s, const u8 ip[4], u16 port) {
  struct sockaddr_in a;
  addr_of(&a, ip, port);
  if (connect(SOCK(s), (struct sockaddr *)&a, sizeof a) == 0) return 1;
  return ns_wouldblock() ? 0 : -1;
}
static int ns_bind(hsock s, const u8 ip[4], u16 port) {
  int one = 1;
  setsockopt(SOCK(s), SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
  struct sockaddr_in a;
  addr_of(&a, ip, port);
  return bind(SOCK(s), (struct sockaddr *)&a, sizeof a) == 0;
}
static int ns_listen(hsock s) { return listen(SOCK(s), 4) == 0; }
/* A waiting connection, or NO_SOCK; the peer's address in network order */
static hsock ns_accept(hsock s, u8 ip[4], u16 *port) {
  struct sockaddr_in a;
  socklen_t l = sizeof a;
  hsock n = (hsock)accept(SOCK(s), (struct sockaddr *)&a, &l);
  if (n == NO_SOCK) return NO_SOCK;
  ns_nonblock(n);
  int one = 1;
  setsockopt(SOCK(n), IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
  memcpy(ip, &a.sin_addr.s_addr, 4);
  *port = ntohs(a.sin_port);
  return n;
}
/* Bytes sent (0 = try later), or -1 */
static int ns_send(hsock s, const u8 *b, u32 n) {
  int r = send(SOCK(s), (const char *)b, (int)n, SEND_FLAGS);
  if (r >= 0) return r;
  return ns_wouldblock() ? 0 : -1;
}
/* Bytes received, 0 = nothing yet, -1 = error, -2 = the peer closed the connection */
static int ns_recv(hsock s, u8 *b, u32 n) {
  int r = recv(SOCK(s), (char *)b, (int)n, 0);
  if (r > 0) return r;
  if (r == 0) return -2;
  return ns_wouldblock() ? 0 : -1;
}
/* Connection state of a socket with no data waiting: 1 = peer closed, -1 = error, 0 = open */
static int ns_closed(hsock s) {
  int rd, wr, ex;
  ns_poll(s, &rd, &wr, &ex);
  if (ex) return -1;
  if (!rd) return 0;
  char b;
  int r = recv(SOCK(s), &b, 1, MSG_PEEK);
  if (r == 0) return 1;
  if (r < 0 && !ns_wouldblock()) return -1;
  return 0;
}
/* A non-blocking connect: 1 = connected, 0 = still in progress, -1 = failed */
static int ns_connected(hsock s) {
  int rd, wr, ex, err = 0;
  ns_poll(s, &rd, &wr, &ex);
  if (!wr && !ex) return 0;
  socklen_t l = sizeof err;
  getsockopt(SOCK(s), SOL_SOCKET, SO_ERROR, (char *)&err, &l);
  return (ex || err) ? -1 : 1;
}

typedef struct {
  char host[256];
  volatile int state; /* 0 idle, 1 looking up, 2 done */
  int ok;
  u8 ip[4]; /* network order */
} dnsJob;

static void dns_work(void *p) {
  dnsJob *j = (dnsJob *)p;
  struct addrinfo hints, *res = NULL;
  memset(&hints, 0, sizeof hints);
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  j->ok = 0;
  if (net_init() && getaddrinfo(j->host, NULL, &hints, &res) == 0 && res) {
    memcpy(j->ip, &((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr, 4);
    j->ok = 1;
    freeaddrinfo(res);
  }
  MEMBAR();
  j->state = 2;
}

/* ================================================================== board */
typedef struct {
  int z80, bank, bankD, gate, romSel; /* machine struct */
  int reset, mapper;                  /* rvmMachine (start of the machine struct) */
  int outF, tag;                      /* z80 struct */
} m4Offsets;

/* Sockets, as the real board has them: entry 0 reports DNS lookups, 1..4 are TCP sockets */
#define NSOCK 5
#define SEND_QUEUE 65536 /* data a socket may still have to send */
enum { SK_OK = 0, SK_CONNECTING = 1, SK_SENDING = 2, SK_CLOSED = 3, SK_ACCEPTING = 4, SK_LOOKUP = 5, SK_ERROR = 0xF0 };

typedef struct {
  int used;     /* allocated with C_NETSOCKET */
  int conn;     /* connected (by C_NETCONNECT or C_NETACCEPT) */
  hsock fd;
  u8 status;    /* SK_ */
  u8 lastcmd;
  u8 ip[4];     /* peer (or bound) address, network order */
  u16 port;
  u8 *out;      /* data still to send */
  u32 outLen;
} m4Sock;

typedef struct {
  char name[NAMELEN]; /* long name, as the CPC can show it */
  char sname[13];     /* 8.3 name, as listed by |DIR / CAT */
  int isdir, readonly;
  u32 size;
} m4DirEnt;

typedef struct m4 {
  u8 rom[0x4000];
  u8 romD[0x4000];
  u8 image[0x4000];
  u8 cmd[0x10100];
  u32 cmdLen;

  char root[PATHLEN / 2]; /* SD card folder on the host */
  char cwd[PATHLEN];      /* current dir relative to root, SEP separated, "" = root */
  hfile fd[MAX_FD];

  m4DirEnt *dir;
  int dirCount, dirPos, dirValid;

  int slot;
  void *machine;
  m4Offsets o;
  z80out prevOut;
  mAction prevMapper;
  mReset prevReset;
  FILE *log;
  u32 commands;

  /* WiFi settings. With WiFi on, the board uses the host's internet connection; the
     SSID and password are kept for |NETSET / |NETSTAT / C_GETNETWORK, as on the real board. */
  int netOn;
  char netName[16], ssid[33], pw[65];
  u32 netChanged; /* bumped when the CPC changes the settings with |NETSET */

  m4Sock sock[NSOCK];
  dnsJob dns;       /* the lookup reported in socket entry 0 */
  int netActive;    /* sockets or a lookup to look after */
  u64 lastPoll;
  u8 *httpMem;      /* |HTTPMEM download, read back with C_COPYBUF */
  u32 httpLen;
} m4;

/* ------------------------------------------------------------------ registry machine -> m4 */
#define MAX_INST 16
static struct { void *machine; m4 *ctx; } g_inst[MAX_INST];

static m4 *lookup(void *machine) {
  for (int i = 0; i < MAX_INST; i++)
    if (g_inst[i].machine == machine) return g_inst[i].ctx;
  return NULL;
}

static void logf_(m4 *c, const char *fmt, ...) {
  if (!c->log) return;
  va_list ap;
  va_start(ap, fmt);
  vfprintf(c->log, fmt, ap);
  va_end(ap);
  fputc('\n', c->log);
  fflush(c->log);
}

/* ------------------------------------------------------------------ helpers */
#define FIELD(T, base, off) (*(T *)((u8 *)(base) + (off)))

static int is_sep(char ch) { return ch == '/' || ch == '\\'; }

/* An SD folder path from the user: native separators, no trailing separator */
static int norm_root(const char *in, char *out, size_t n) {
  if (strlen(in) >= n) return 0;
  strcpy(out, in);
#ifdef _WIN32
  for (char *s = out; *s; s++)
    if (*s == '/') *s = '\\';
#endif
  size_t rl = strlen(out);
  while (rl > ROOT_MIN && is_sep(out[rl - 1])) out[--rl] = 0;
  return 1;
}

static int wildmatch(const char *p, const char *s) { /* case-insensitive * ? */
  for (; *p; p++, s++) {
    if (*p == '*') {
      while (p[1] == '*') p++;
      if (!p[1]) return 1;
      for (; *s; s++)
        if (wildmatch(p + 1, s)) return 1;
      return wildmatch(p + 1, s);
    }
    if (!*s) return 0;
    if (*p != '?' && toupper((u8)*p) != toupper((u8)*s)) return 0;
  }
  return *s == 0;
}

/* Build an 8.3 name for display (the host's own alias, when it has one) */
static void make_short(const char *lng, const char *alt, char out[13]) {
  if (alt && alt[0]) lng = alt;
  const char *dot = strrchr(lng, '.');
  if (dot == lng) dot = NULL;
  char base[NAMELEN], ext[NAMELEN];
  int bl = 0, el = 0;
  for (const char *p = lng; *p && (!dot || p < dot); p++)
    if (*p != ' ' && *p != '.' && bl < 250) base[bl++] = (char)toupper((u8)*p);
  base[bl] = 0;
  if (dot)
    for (const char *p = dot + 1; *p; p++)
      if (*p != ' ' && el < 250) ext[el++] = (char)toupper((u8)*p);
  ext[el] = 0;
  if (bl > 8) { base[6] = '~'; base[7] = '1'; base[8] = 0; }
  if (el > 3) ext[3] = 0;
  if (ext[0]) snprintf(out, 13, "%s.%s", base, ext);
  else snprintf(out, 13, "%s", base);
}

/* Find an entry of host directory 'dir' matching CPC name 'comp' (long or 8.3 name,
   case-insensitive). On success writes the real host name into 'real' and returns 1. */
static int find_entry(const char *dir, const char *comp, char *real, int realLen, int *isdir) {
  hostDir *h = hd_open(dir);
  if (!h) return 0;
  hostEnt e;
  int found = 0;
  while (!found && hd_next(h, &e)) {
    char lname[NAMELEN], sname[13];
    to_cpc(e.name, lname, sizeof lname);
    make_short(lname, e.alt, sname);
    if (!ci_cmp(lname, comp) || !ci_cmp(sname, comp)) {
      snprintf(real, realLen, "%s", e.name);
      if (isdir) *isdir = e.isdir;
      found = 1;
    }
  }
  hd_close(h);
  return found;
}

/* Resolve a CPC path (relative to cwd, or absolute with leading '/') into
   rel = path relative to root ("" = root) and full = absolute host path.
   Each component is matched case-insensitively against long and 8.3 names; the last
   component may not exist (for create). Returns FR_OK or an FR_ error. */
static int resolve(m4 *c, const char *cpath, char *rel, char *full, int *exists, int *isdir) {
  char path[600];
  strncpy(path, cpath, sizeof path - 1);
  path[sizeof path - 1] = 0;
  /* trim trailing spaces */
  for (int n = (int)strlen(path); n > 0 && path[n - 1] == ' '; n--) path[n - 1] = 0;
  char *p = path;
  if (((p[0] | 0x20) >= 'a' && (p[0] | 0x20) <= 'z') && p[1] == ':') p += 2; /* drop drive letter */

  char cur[PATHLEN];
  if (is_sep(*p)) cur[0] = 0;
  else strcpy(cur, c->cwd);

  if (exists) *exists = 1;
  if (isdir) *isdir = 1; /* root / empty path */
  char *tok = p;
  int last;
  do {
    char *end = tok;
    while (*end && !is_sep(*end)) end++;
    last = (*end == 0);
    char comp[NAMELEN];
    size_t len = (size_t)(end - tok);
    if (len >= sizeof comp) return FR_INVALID_NAME;
    memcpy(comp, tok, len);
    comp[len] = 0;
    tok = end + (*end ? 1 : 0);
    if (!comp[0] || !strcmp(comp, ".")) continue;
    if (strchr(comp, ':') || strchr(comp, '*') || strchr(comp, '?')) return FR_INVALID_NAME;
    if (!strcmp(comp, "..")) {
      char *s = strrchr(cur, SEP);
      if (s) *s = 0;
      else cur[0] = 0;
      continue;
    }
    char here[PATHLEN], real[NAMELEN];
    join(here, c->root, cur);
    int d = 0;
    if (!find_entry(here, comp, real, sizeof real, &d)) {
      if (!last) return FR_NO_PATH;
      snprintf(real, sizeof real, "%s", comp);
      if (exists) *exists = 0;
      d = 0;
    } else if (!last && !d) return FR_NO_PATH;
    if (isdir) *isdir = d;
    if (strlen(c->root) + strlen(cur) + strlen(real) + 3 >= PATHLEN) return FR_INVALID_NAME;
    if (cur[0]) {
      size_t l = strlen(cur);
      cur[l] = SEP;
      cur[l + 1] = 0;
    }
    strcat(cur, real);
  } while (!last);

  if (rel) strcpy(rel, cur);
  if (full) join(full, c->root, cur);
  return FR_OK;
}

/* ------------------------------------------------------------------ response */
static u8 *R(m4 *c) { return c->rom + ROM_RESPONSE; }

/* Response: [0] = size (not counting itself), [1..2] = command, [3..] = data */
static void reply(m4 *c, u16 cmd, const void *data, u32 len) {
  u8 *r = R(c);
  if (len > RESP_LIMIT - 3) len = RESP_LIMIT - 3;
  if (data && len) memmove(r + 3, data, len);
  u32 sz = len + 2;
  r[0] = (u8)(sz > 255 ? 255 : sz);
  r[1] = (u8)cmd;
  r[2] = (u8)(cmd >> 8);
}
static void reply_byte(m4 *c, u16 cmd, u8 v) { reply(c, cmd, &v, 1); }
static void reply_str(m4 *c, u16 cmd, const char *s) { reply(c, cmd, s, (u32)strlen(s) + 1); }

/* ------------------------------------------------------------------ sockets */
static void str_arg(const u8 *d, u32 n, u32 *pos, char *out, int max);

/* The socket table at &FE00, 16 bytes per socket: status, last command, bytes waiting (16 bit),
   IP address as a little-endian number (+7 = first part), port (16 bit) */
static u8 *sockinfo(m4 *c, int s) { return c->rom + ROM_SOCKINFO + s * 16; }

static void sock_sync(m4 *c, int s, u32 waiting) {
  m4Sock *k = &c->sock[s];
  u8 *p = sockinfo(c, s);
  if (waiting > 0xFFFF) waiting = 0xFFFF;
  p[0] = k->status;
  p[1] = k->lastcmd;
  p[2] = (u8)waiting;
  p[3] = (u8)(waiting >> 8);
  for (int i = 0; i < 4; i++) p[4 + i] = k->ip[3 - i];
  p[8] = (u8)k->port;
  p[9] = (u8)(k->port >> 8);
}

static void net_update_active(m4 *c) {
  int a = c->dns.state != 0;
  for (int s = 1; s < NSOCK; s++) a |= c->sock[s].used;
  c->netActive = a;
}

static void sock_free(m4 *c, int s) {
  m4Sock *k = &c->sock[s];
  if (k->used && k->fd != NO_SOCK) ns_close(k->fd);
  free(k->out);
  memset(k, 0, sizeof *k);
  k->fd = NO_SOCK;
  sock_sync(c, s, 0);
}

static void net_close_all(m4 *c) {
  for (int s = 1; s < NSOCK; s++) sock_free(c, s);
  memset(c->sock, 0, sizeof c->sock[0]); /* entry 0: last lookup */
  c->sock[0].fd = NO_SOCK;
  memset(c->rom + ROM_SOCKINFO, 0, NSOCK * 16);
  net_update_active(c);
}

/* Send what a socket still has queued */
static void sock_flush(m4Sock *k) {
  while (k->outLen) {
    int n = ns_send(k->fd, k->out, k->outLen);
    if (n < 0) { k->status = SK_ERROR; k->outLen = 0; return; }
    if (n == 0) return;
    memmove(k->out, k->out + n, k->outLen - (u32)n);
    k->outLen -= (u32)n;
  }
  if (k->status == SK_SENDING) k->status = SK_OK;
}

/* Bring the socket table up to date: finished connects, accepts, lookups and sends,
   data waiting, and connections the other side closed */
static void net_poll(m4 *c) {
  if (c->dns.state == 2) {
    MEMBAR();
    m4Sock *z = &c->sock[0];
    if (c->dns.ok) { memcpy(z->ip, c->dns.ip, 4); z->status = SK_OK; }
    else z->status = SK_ERROR;
    c->dns.state = 0;
    sock_sync(c, 0, 0);
    logf_(c, "  lookup %s -> %s", c->dns.host, c->dns.ok ? "found" : "failed");
  }
  for (int s = 1; s < NSOCK; s++) {
    m4Sock *k = &c->sock[s];
    if (!k->used) continue;
    if (k->status == SK_CONNECTING) {
      int r = ns_connected(k->fd);
      if (r > 0) { k->status = SK_OK; k->conn = 1; logf_(c, "  socket %d connected", s); }
      else if (r < 0) { k->status = SK_ERROR; logf_(c, "  socket %d: connect failed", s); }
    } else if (k->status == SK_ACCEPTING) {
      u8 ip[4];
      u16 port;
      hsock n = ns_accept(k->fd, ip, &port);
      if (n != NO_SOCK) { /* the connection takes the listening socket's place, as on the board */
        ns_close(k->fd);
        k->fd = n;
        k->conn = 1;
        memcpy(k->ip, ip, 4);
        k->port = port;
        k->status = SK_OK;
        logf_(c, "  socket %d accepted %d.%d.%d.%d:%u", s, ip[0], ip[1], ip[2], ip[3], port);
      }
    } else if (k->status == SK_SENDING)
      sock_flush(k);
    u32 waiting = 0;
    if (k->conn && (k->status == SK_OK || k->status == SK_SENDING)) {
      waiting = ns_pending(k->fd);
      if (!waiting) { /* closed by the other side only once everything it sent has been read */
        int cl = ns_closed(k->fd);
        if (cl > 0) k->status = SK_CLOSED;
        else if (cl < 0) k->status = SK_ERROR;
      }
    }
    sock_sync(c, s, waiting);
  }
  net_update_active(c);
}

static void net_tick(m4 *c) {
  u64 t = now_ms();
  if (t != c->lastPoll) {
    c->lastPoll = t;
    net_poll(c);
  }
}

static int sock_arg(m4 *c, const u8 *d, u32 n) {
  if (n < 1) return -1;
  int s = d[0];
  return (s >= 1 && s < NSOCK && c->sock[s].used) ? s : -1;
}
/* An address from a command: little-endian number, as in the socket table */
static void ip_arg(const u8 *d, u8 ip[4]) {
  for (int i = 0; i < 4; i++) ip[i] = d[3 - i];
}

static void cmd_socket(m4 *c, u16 cmd, const u8 *d, u32 n) {
  int s = sock_arg(c, d, n);
  m4Sock *k = s > 0 ? &c->sock[s] : NULL;
  u8 res = 0xFF;
  switch (cmd) {
  case C_NETSOCKET: { /* domain, type, protocol: always TCP */
    for (s = 1; s < NSOCK && c->sock[s].used; s++) ;
    hsock fd = (c->netOn && s < NSOCK) ? ns_tcp() : NO_SOCK;
    if (fd != NO_SOCK) {
      k = &c->sock[s];
      memset(k, 0, sizeof *k);
      k->fd = fd;
      k->used = 1;
      sock_sync(c, s, 0);
      res = (u8)s;
      logf_(c, "  socket %d", s);
    }
    break;
  }
  case C_NETCONNECT: /* socket, ip, port */
    if (k && n >= 7 && !k->conn) {
      ip_arg(d + 1, k->ip);
      k->port = (u16)(d[5] | d[6] << 8);
      k->lastcmd = 3;
      int r = ns_connect(k->fd, k->ip, k->port);
      k->status = r < 0 ? SK_ERROR : SK_CONNECTING; /* the next poll reports the connection */
      sock_sync(c, s, 0);
      logf_(c, "  socket %d connect %d.%d.%d.%d:%u", s, k->ip[0], k->ip[1], k->ip[2], k->ip[3], k->port);
      if (r >= 0) res = 0;
    }
    break;
  case C_NETCLOSE:
    if (k) { sock_free(c, s); logf_(c, "  socket %d closed", s); }
    res = 0;
    break;
  case C_NETSEND: { /* socket, size, data */
    u32 len = n >= 3 ? (u32)(d[1] | d[2] << 8) : 0;
    if (len > n - 3) len = n >= 3 ? n - 3 : 0;
    if (!k || !k->conn || k->status == SK_ERROR || k->status == SK_CLOSED) break;
    const u8 *data = d + 3;
    k->lastcmd = 1;
    if (!k->outLen) {
      int r = ns_send(k->fd, data, len);
      if (r < 0) { k->status = SK_ERROR; sock_sync(c, s, 0); break; }
      data += r;
      len -= (u32)r;
    }
    if (len) { /* the rest goes out from the poll; status 2 until then */
      if (k->outLen + len > SEND_QUEUE) break;
      if (!k->out && !(k->out = (u8 *)malloc(SEND_QUEUE))) break;
      memcpy(k->out + k->outLen, data, len);
      k->outLen += len;
      k->status = SK_SENDING;
    }
    sock_sync(c, s, ns_pending(k->fd));
    res = 0;
    break;
  }
  case C_NETBIND: /* socket, ip (0 = any), port */
    if (k && n >= 7) {
      ip_arg(d + 1, k->ip);
      k->port = (u16)(d[5] | d[6] << 8);
      if (ns_bind(k->fd, k->ip, k->port)) res = 0;
      logf_(c, "  socket %d bind port %u -> %s", s, k->port, res ? "failed" : "ok");
    }
    break;
  case C_NETLISTEN:
    if (k && ns_listen(k->fd)) res = 0;
    break;
  case C_NETACCEPT: /* the poll takes the connection when it comes */
    if (k) {
      k->status = SK_ACCEPTING;
      k->lastcmd = 4;
      sock_sync(c, s, 0);
      res = 0;
    }
    break;
  }
  net_update_active(c);
  reply_byte(c, cmd, res);
}

/* socket, size -> result, size received, data */
static void cmd_recv(m4 *c, const u8 *d, u32 n) {
  u8 *r = R(c);
  int s = sock_arg(c, d, n);
  u32 want = n >= 3 ? (u32)(d[1] | d[2] << 8) : 0, got = 0;
  u8 res = 0xFF;
  if (want > 0x800) want = 0x800;
  if (s > 0 && c->sock[s].conn) {
    m4Sock *k = &c->sock[s];
    int g = want ? ns_recv(k->fd, r + 6, want) : 0;
    k->lastcmd = 5;
    if (g >= 0) { got = (u32)g; res = 0; }
    else if (g == -2) { res = 0; k->status = SK_CLOSED; }
    else k->status = SK_ERROR;
    sock_sync(c, s, ns_pending(k->fd));
  }
  r[3] = res;
  r[4] = (u8)got;
  r[5] = (u8)(got >> 8);
  reply(c, C_NETRECV, NULL, 3 + got);
}

/* host name -> lookup in progress; socket entry 0 gets the result */
static void cmd_hostip(m4 *c, const u8 *d, u32 n) {
  char host[256];
  u32 pos = 0;
  str_arg(d, n, &pos, host, sizeof host);
  if (!c->netOn || !host[0] || c->dns.state) { reply_byte(c, C_NETHOSTIP, 0xFF); return; }
  m4Sock *z = &c->sock[0];
  memset(z->ip, 0, 4);
  z->status = SK_LOOKUP;
  z->lastcmd = 2;
  sock_sync(c, 0, 0);
  snprintf(c->dns.host, sizeof c->dns.host, "%s", host);
  c->dns.ok = 0;
  c->dns.state = 1;
  if (!start_dns(&c->dns)) dns_work(&c->dns); /* no thread: look it up now */
  net_update_active(c);
  logf_(c, "  lookup %s", host);
  reply_byte(c, C_NETHOSTIP, 1);
}

/* ------------------------------------------------------------------ files */
static void close_fd(m4 *c, int f) {
  if (f > 0 && f < MAX_FD && c->fd[f]) {
    hf_close(c->fd[f]);
    c->fd[f] = 0;
  }
}
static void close_all(m4 *c) {
  for (int i = 1; i < MAX_FD; i++) close_fd(c, i);
}
static hfile get_fd(m4 *c, int f) { return (f > 0 && f < MAX_FD) ? c->fd[f] : 0; }

static void cmd_open(m4 *c, const u8 *d, u32 n) {
  u8 out[2] = {0xFF, FR_INVALID_PARAMETER};
  if (n < 2) { reply(c, C_OPEN, out, 2); return; }
  u8 mode = d[0];
  char name[600];
  u32 l = 0;
  for (u32 i = 1; i < n && d[i] && l < sizeof name - 1; i++) name[l++] = (char)d[i];
  name[l] = 0;

  int real = (mode & FA_REALMODE) != 0, m = mode & 0x7F;
  int rd = (m & FA_READ) != 0, wr = (m & FA_WRITE) != 0, disp = D_EXISTING;
  if (!rd && !wr) rd = 1;
  if ((m & FA_OPEN_APPEND) == FA_OPEN_APPEND || (m & FA_OPEN_ALWAYS)) disp = D_ALWAYS;
  if (m & FA_CREATE_ALWAYS) disp = D_CREATE;
  if (m & FA_CREATE_NEW) disp = D_NEW;

  int f;
  if (!real) {
    f = (m & FA_WRITE) ? 2 : 1;
    close_fd(c, f);
  } else {
    for (f = 3; f < MAX_FD && c->fd[f]; f++) ;
    if (f >= MAX_FD) { out[1] = FR_TOO_MANY_OPEN_FILES; reply(c, C_OPEN, out, 2); return; }
  }

  char full[PATHLEN];
  int exists, isdir;
  int r = resolve(c, name, NULL, full, &exists, &isdir);
  hfile h = 0;
  if (r == FR_OK && exists && isdir) r = FR_NO_FILE;
  if (r == FR_OK) h = hf_open(full, rd, wr, disp, &r);
  /* AMSDOS behaviour: LOAD"NAME" also finds NAME.BAS / NAME.BIN */
  if (!h && !(m & FA_WRITE) && !strchr(name, '.') && l + 4 < sizeof name) {
    static const char *exts[] = {".BAS", ".BIN", "."};
    for (int i = 0; i < 3 && !h; i++) {
      char alt[600];
      snprintf(alt, sizeof alt, "%s%s", name, exts[i]);
      if (resolve(c, alt, NULL, full, &exists, &isdir) == FR_OK && exists && !isdir) {
        h = hf_open(full, rd, wr, disp, NULL);
        if (h) r = FR_OK;
      }
    }
  }
  if (!h) {
    if (r == FR_OK) r = FR_NO_FILE;
    out[0] = 0xFF;
    out[1] = (u8)r;
    logf_(c, "  OPEN '%s' mode %02X -> error %d", name, mode, r);
    reply(c, C_OPEN, out, 2);
    return;
  }
  if ((m & FA_OPEN_APPEND) == FA_OPEN_APPEND) hf_seek_end(h);
  c->fd[f] = h;
  out[0] = (u8)f;
  out[1] = FR_OK;
  logf_(c, "  OPEN '%s' mode %02X -> fd %d", name, mode, f);
  reply(c, C_OPEN, out, 2);
}

static void cmd_read(m4 *c, u16 cmd, const u8 *d, u32 n) {
  u8 *r = R(c);
  hfile h = n >= 1 ? get_fd(c, d[0]) : 0;
  u32 want = n >= 3 ? (u32)(d[1] | d[2] << 8) : 0;
  if (want > 0x800) want = 0x800;
  u32 got = 0;
  u8 res = FR_OK;
  u32 dataOff = cmd == C_READ2 ? 8 : 4;
  if (!h) res = FR_INVALID_OBJECT;
  else if (!hf_read(h, r + dataOff, want, &got)) res = FR_DISK_ERR;
  if (got < want) memset(r + dataOff + got, 0, want - got);
  if (cmd == C_READ2) {
    r[3] = res ? res : (got < want ? 20 : 0); /* 20 = EOF reached */
    r[4] = (u8)got;
    r[5] = (u8)(got >> 8);
    r[6] = r[7] = 0;
  } else
    r[3] = res;
  reply(c, cmd, NULL, dataOff - 3 + got);
}

static void cmd_write(m4 *c, u16 cmd, const u8 *d, u32 n) {
  hfile h = n >= 1 ? get_fd(c, d[0]) : 0;
  const u8 *data;
  u32 len;
  if (cmd == C_WRITE2) {
    len = n >= 3 ? (u32)(d[1] | d[2] << 8) : 0;
    data = d + 3;
    if (len > n - 3) len = n >= 3 ? n - 3 : 0;
  } else {
    data = d + 1;
    len = n >= 1 ? n - 1 : 0;
  }
  u8 res = FR_OK;
  if (!h) res = FR_INVALID_OBJECT;
  else if (len && !hf_write(h, data, len)) res = FR_DISK_ERR;
  reply_byte(c, cmd, res);
}

static int list_dir(m4 *c, const char *arg) {
  /* arg = "" | "path" | "pattern" | "path/pattern" */
  char path[600], pat[NAMELEN] = "*";
  strncpy(path, arg, sizeof path - 1);
  path[sizeof path - 1] = 0;
  if (strchr(path, '*') || strchr(path, '?')) {
    char *s = strrchr(path, '/');
    char *b = strrchr(path, '\\');
    if (b > s) s = b;
    if (s) { snprintf(pat, sizeof pat, "%s", s + 1); s[1] = 0; }
    else { snprintf(pat, sizeof pat, "%s", path); path[0] = 0; }
  }
  char full[PATHLEN];
  int exists, isdir;
  if (resolve(c, path, NULL, full, &exists, &isdir) != FR_OK || !exists) return 0;
  if (!isdir) { /* a file name: list just that */
    char *s = strrchr(full, SEP);
    if (!s) return 0;
    to_cpc(s + 1, pat, sizeof pat);
    *s = 0;
  }
  free(c->dir);
  c->dir = NULL;
  c->dirCount = c->dirPos = 0;
  c->dirValid = 1;

  hostDir *h = hd_open(full);
  if (!h) return 1;
  int cap = 0;
  hostEnt he;
  while (hd_next(h, &he)) {
    if (he.name[0] == '.') continue; /* hidden dot-files */
    if (he.hidden || he.system) continue;
    m4DirEnt e;
    memset(&e, 0, sizeof e);
    to_cpc(he.name, e.name, sizeof e.name);
    make_short(e.name, he.alt, e.sname);
    if (!wildmatch(pat, e.name) && !wildmatch(pat, e.sname)) continue;
    e.isdir = he.isdir;
    e.readonly = he.readonly;
    e.size = he.size > 0xFFFFFFFFu ? 0xFFFFFFFFu : (u32)he.size;
    if (c->dirCount == cap) {
      cap = cap ? cap * 2 : 64;
      m4DirEnt *grown = (m4DirEnt *)realloc(c->dir, sizeof(m4DirEnt) * cap);
      if (!grown) break;
      c->dir = grown;
    }
    c->dir[c->dirCount++] = e;
  }
  hd_close(h);
  /* directories first, then by name */
  for (int i = 1; i < c->dirCount; i++)
    for (int j = i; j > 0; j--) {
      m4DirEnt *a = &c->dir[j - 1], *b = &c->dir[j];
      int sw = (a->isdir != b->isdir) ? b->isdir : ci_cmp(a->name, b->name) > 0;
      if (!sw) break;
      m4DirEnt t = *a; *a = *b; *b = t;
    }
  return 1;
}

static void cmd_readdir(m4 *c, const u8 *d, u32 n) {
  if (!c->dirValid) list_dir(c, "");
  if (c->dirPos >= c->dirCount) { /* end of listing */
    c->dirValid = 0;
    reply(c, C_READDIR, NULL, 0);
    return;
  }
  m4DirEnt *e = &c->dir[c->dirPos++];
  char buf[300];
  memset(buf, 0, sizeof buf);
  u32 kb = e->size == 0xFFFFFFFFu ? 9999 : (e->size + 1023) / 1024;
  if (n >= 1 && d[0]) { /* |LS: long names, max length d[0] */
    int max = d[0] > 250 ? 250 : d[0];
    int len;
    if (e->isdir) len = snprintf(buf, sizeof buf, ">%.*s", max - 1, e->name);
    else {
      len = snprintf(buf, sizeof buf, "%.*s", max, e->name);
      char sz[16];
      /* the ROM prints this at column width-3 and does not add a newline itself */
      if (kb > 999) snprintf(sz, sizeof sz, "%3uM\r\n", (kb + 1023) / 1024);
      else snprintf(sz, sizeof sz, "%3uK\r\n", kb);
      memcpy(buf + len + 1, sz, strlen(sz) + 1);
      len += 1 + (int)strlen(sz);
    }
    reply(c, C_READDIR, buf, (u32)len + 1);
    return;
  }
  /* |DIR / CAT / |UDIR: "NAME    .EXT" + " 123K" + \0 + size in K (16 bit) */
  if (e->isdir) {
    snprintf(buf, sizeof buf, ">%-16.16s", e->name);
  } else {
    char base[9] = "", ext[4] = "";
    const char *dot = strchr(e->sname, '.');
    snprintf(base, sizeof base, "%.*s", dot ? (int)(dot - e->sname) : 8, e->sname);
    if (dot) snprintf(ext, sizeof ext, "%s", dot + 1);
    if (kb > 999) kb = 999;
    snprintf(buf, sizeof buf, "%-8s.%-3s %3uK", base, ext, kb);
    if (e->readonly) buf[9] |= 0x80;
  }
  buf[17] = 0;
  buf[18] = (u8)kb;
  buf[19] = (u8)(kb >> 8);
  reply(c, C_READDIR, buf, 20);
}

static void cmd_getpath(m4 *c) {
  char p[PATHLEN + 2] = "/";
  to_cpc(c->cwd, p + 1, sizeof p - 1);
  for (char *s = p; *s; s++)
    if (*s == '\\') *s = '/';
  reply_str(c, C_GETPATH, p);
}

static void cmd_cd(m4 *c, const u8 *d, u32 n) {
  char name[600];
  u32 l = 0;
  for (u32 i = 0; i < n && d[i] && l < sizeof name - 1; i++) name[l++] = (char)d[i];
  name[l] = 0;
  char rel[PATHLEN];
  int exists, isdir;
  if (resolve(c, name, rel, NULL, &exists, &isdir) == FR_OK && exists && isdir) {
    strcpy(c->cwd, rel);
    c->dirValid = 0;
    reply_byte(c, C_CD, 0);
  } else
    reply_byte(c, C_CD, 0xFF);
}

static void str_arg(const u8 *d, u32 n, u32 *pos, char *out, int max) {
  int l = 0;
  while (*pos < n && d[*pos] && l < max - 1) out[l++] = (char)d[(*pos)++];
  out[l] = 0;
  if (*pos < n) (*pos)++; /* skip NUL */
}

static void cmd_fstat(m4 *c, const u8 *d, u32 n) {
  char name[600];
  u32 pos = 0;
  str_arg(d, n, &pos, name, sizeof name);
  u8 out[300];
  memset(out, 0, sizeof out);
  char full[PATHLEN];
  int exists, isdir;
  hostEnt e;
  u16 fdate = 0, ftime = 0;
  if (resolve(c, name, NULL, full, &exists, &isdir) != FR_OK || !exists || !host_stat(full, &e, &fdate, &ftime)) {
    out[0] = FR_NO_FILE;
    reply(c, C_FSTAT, out, 1);
    return;
  }
  u32 size = e.size > 0xFFFFFFFFu ? 0xFFFFFFFFu : (u32)e.size;
  memcpy(out + 1, &size, 4);
  out[5] = (u8)fdate; out[6] = (u8)(fdate >> 8);
  out[7] = (u8)ftime; out[8] = (u8)(ftime >> 8);
  u8 attr = 0;
  if (e.readonly) attr |= 1;
  if (e.hidden) attr |= 2;
  if (e.system) attr |= 4;
  if (isdir) attr |= 0x10;
  if (e.archive) attr |= 0x20;
  out[9] = attr;
  const char *s = strrchr(full, SEP);
  char lname[NAMELEN];
  to_cpc(s ? s + 1 : full, lname, sizeof lname);
  make_short(lname, NULL, (char *)out + 10);
  snprintf((char *)out + 23, 256, "%s", lname);
  reply(c, C_FSTAT, out, 23 + 256);
}

static void cmd_two_names(m4 *c, u16 cmd, const u8 *d, u32 n) {
  /* RENAME: "new\0old\0", COPYFILE: "src\0dst\0" */
  char a[600], b[600];
  u32 pos = 0;
  str_arg(d, n, &pos, a, sizeof a);
  str_arg(d, n, &pos, b, sizeof b);
  const char *src = cmd == C_RENAME ? b : a, *dst = cmd == C_RENAME ? a : b;
  char fs[PATHLEN], fdst[PATHLEN];
  int es, ed, ds, dd;
  int r = resolve(c, src, NULL, fs, &es, &ds);
  if (r == FR_OK && !es) r = FR_NO_FILE;
  if (r == FR_OK) r = resolve(c, dst, NULL, fdst, &ed, &dd);
  if (r == FR_OK && ed && dd) { /* destination is a directory: keep the file name */
    const char *s = strrchr(fs, SEP);
    if (s && strlen(fdst) + strlen(s) < PATHLEN) strcat(fdst, s);
  }
  if (r == FR_OK) r = cmd == C_RENAME ? host_rename(fs, fdst) : host_copy(fs, fdst);
  char out[80];
  out[0] = (char)r;
  snprintf(out + 1, sizeof out - 1, "%s", r ? "Error.\r\n" : "");
  reply(c, cmd, out, 1 + (u32)strlen(out + 1) + 1);
}

static void cmd_name_op(m4 *c, u16 cmd, const u8 *d, u32 n) {
  char name[600];
  u32 pos = 0;
  str_arg(d, n, &pos, name, sizeof name);
  char full[PATHLEN];
  int exists, isdir;
  int r = resolve(c, name, NULL, full, &exists, &isdir);
  if (r == FR_OK) {
    if (cmd == C_MAKEDIR) r = exists ? FR_EXIST : host_mkdir(full);
    else r = !exists ? FR_NO_FILE : host_remove(full, isdir); /* ERASEFILE */
  }
  reply_byte(c, cmd, (u8)r);
}

/* ------------------------------------------------------------------ network */
static void copy_field(char *dst, int max, const char *s, int len) {
  if (len > max - 1) len = max - 1;
  memcpy(dst, s, len);
  dst[len] = 0;
}

/* |NETSET,"name=CPC6128, ssid=NETGEAR, pw=12345678, dhcp=1, ..." */
static void cmd_setnetwork(m4 *c, const u8 *d, u32 n) {
  char s[600];
  u32 pos = 0;
  str_arg(d, n, &pos, s, sizeof s);
  char *p = s;
  while (*p) {
    while (*p == ' ' || *p == ',') p++;
    char *key = p;
    while (*p && *p != '=' && *p != ',') p++;
    if (*p != '=') continue;
    int klen = (int)(p - key);
    char *val = ++p;
    while (*p && *p != ',') p++;
    int vlen = (int)(p - val);
    while (vlen > 0 && val[vlen - 1] == ' ') vlen--;
    if (klen == 4 && !ci_ncmp(key, "name", 4)) copy_field(c->netName, sizeof c->netName, val, vlen);
    else if (klen == 4 && !ci_ncmp(key, "ssid", 4)) copy_field(c->ssid, sizeof c->ssid, val, vlen);
    else if (klen == 2 && !ci_ncmp(key, "pw", 2)) copy_field(c->pw, sizeof c->pw, val, vlen);
  }
  c->netChanged++;
  logf_(c, "  netset name=%s ssid=%s", c->netName, c->ssid);
  reply_byte(c, C_SETNETWORK, 0);
}

static void cmd_netstat(m4 *c) {
  char s[160];
  int len;
  if (!c->netOn) len = snprintf(s, sizeof s, "WiFi is off (turn it on in the M4 Board options).\r\n");
  else if (!c->ssid[0]) len = snprintf(s, sizeof s, "Connected (host network).\r\n");
  else len = snprintf(s, sizeof s, "Connected to %s.\r\n", c->ssid);
  s[len + 1] = (char)(c->netOn ? 5 : 0); /* status byte after the string */
  reply(c, C_NETSTAT, s, len + 2);
}

static void cmd_getnetwork(m4 *c) {
  u8 z[196] = {0};
  memcpy(z, c->netName, strlen(c->netName));
  memcpy(z + 16, c->ssid, strlen(c->ssid) > 32 ? 32 : strlen(c->ssid));
  memcpy(z + 48, c->pw, strlen(c->pw) > 64 ? 64 : strlen(c->pw));
  if (c->netOn) {
    u32 ip = host_ipv4();
    memcpy(z + 112, &ip, 4);
    u8 nm[4] = {255, 255, 255, 0}, gw[4] = {((u8 *)&ip)[0], ((u8 *)&ip)[1], ((u8 *)&ip)[2], 1};
    u8 dns1[4] = {8, 8, 8, 8}, dns2[4] = {8, 8, 4, 4};
    memcpy(z + 116, nm, 4);
    memcpy(z + 120, gw, 4);
    memcpy(z + 124, dns1, 4);
    memcpy(z + 128, dns2, 4);
    z[132] = 1; /* dhcp */
  }
  u8 mac[6] = {0x02, 0x4D, 0x34, 0x52, 0x56, 0x4D}; /* locally administered */
  memcpy(z + 190, mac, 6);
  reply(c, C_GETNETWORK, z, sizeof z);
}

/* "[http[s]://]host[:port][/path]" -> its parts (p is changed) */
static void parse_url(char *p, char *host, int hostLen, int *port, int *secure, const char **path) {
  *secure = 0;
  if (!ci_ncmp(p, "http://", 7)) p += 7;
  else if (!ci_ncmp(p, "https://", 8)) { p += 8; *secure = 1; }
  char *slash = strchr(p, '/');
  copy_field(host, hostLen, p, slash ? (int)(slash - p) : (int)strlen(p));
  *path = slash ? slash : "/";
  *port = *secure ? 443 : 80;
  char *colon = strchr(host, ':');
  if (colon) { *colon = 0; *port = atoi(colon + 1); }
}

/* |HTTPGET,"[@]host[:port]/path[>file]" downloads into the current SD folder */
static void cmd_httpget(m4 *c, const u8 *d, u32 n) {
  char s[600], msg[700], emsg[100];
  u32 pos = 0;
  str_arg(d, n, &pos, s, sizeof s);
  if (!c->netOn) { reply_str(c, C_HTTPGET, "WiFi is off.\r\n"); return; }
  char *p = s;
  int silent = 0, secure, port;
  if (*p == '@') { silent = 1; p++; }
  char *out = strchr(p, '>');
  if (out) *out++ = 0;
  char host[256];
  const char *path;
  parse_url(p, host, sizeof host, &port, &secure, &path);

  /* output file name: after '>', else the last part of the path */
  char fname[260];
  if (out && *out) copy_field(fname, sizeof fname, out, (int)strlen(out));
  else {
    const char *q = strrchr(path, '/');
    q = q ? q + 1 : path;
    int l = (int)strcspn(q, "?#");
    if (l == 0) { q = "index.htm"; l = 9; }
    copy_field(fname, sizeof fname, q, l);
  }
  for (char *f = fname; *f; f++) if (strchr("\\/:*?\"<>|", *f)) *f = '_';

  char full[PATHLEN];
  int exists, isdir;
  if (resolve(c, fname, NULL, full, &exists, &isdir) != FR_OK || (exists && isdir)) {
    reply_str(c, C_HTTPGET, "Bad file name.\r\n");
    return;
  }
  logf_(c, "  httpget host=%s port=%d path=%s -> %s", host, port, path, fname);
  sink k;
  memset(&k, 0, sizeof k);
  k.path = full;
  const char *err = host_http_get(host, port, secure, path, &k, emsg, sizeof emsg);
  c->dirValid = 0;
  if (err) snprintf(msg, sizeof msg, "%s\r\n", err);
  else if (silent) msg[0] = 0;
  else snprintf(msg, sizeof msg, "Downloaded %s (%lu bytes).\r\n", fname, (unsigned long)k.total);
  reply_str(c, C_HTTPGET, msg);
}

/* |HTTPMEM: size, "url" -> bytes downloaded (at most 'size'); the ROM then fetches them in
   chunks with C_COPYBUF and copies them to the CPC address */
static void cmd_httpgetmem(m4 *c, const u8 *d, u32 n) {
  u32 cap = n >= 2 ? (u32)(d[0] | d[1] << 8) : 0, pos = 2;
  char url[600], host[256];
  str_arg(d, n, &pos, url, sizeof url);
  free(c->httpMem);
  c->httpMem = NULL;
  c->httpLen = 0;
  if (c->netOn && cap && url[0] && (c->httpMem = (u8 *)malloc(cap)) != NULL) {
    int port, secure;
    const char *path;
    char emsg[100];
    parse_url(url, host, sizeof host, &port, &secure, &path);
    sink k;
    memset(&k, 0, sizeof k);
    k.mem = c->httpMem;
    k.cap = cap;
    const char *err = host_http_get(host, port, secure, path, &k, emsg, sizeof emsg);
    c->httpLen = err ? 0 : k.total;
    logf_(c, "  httpmem %s%s -> %s (%u bytes)", host, path, err ? err : "ok", c->httpLen);
  }
  u8 out[2] = {(u8)c->httpLen, (u8)(c->httpLen >> 8)};
  reply(c, C_HTTPGETMEM, out, 2);
}

/* offset, size -> that part of the |HTTPMEM download */
static void cmd_copybuf(m4 *c, const u8 *d, u32 n) {
  u32 off = n >= 2 ? (u32)(d[0] | d[1] << 8) : 0, size = n >= 4 ? (u32)(d[2] | d[3] << 8) : 0;
  if (size > RESP_LIMIT - 3) size = RESP_LIMIT - 3;
  u8 *r = R(c) + 3;
  memset(r, 0, size);
  if (c->httpMem && off < c->httpLen)
    memcpy(r, c->httpMem + off, c->httpLen - off < size ? c->httpLen - off : size);
  reply(c, C_COPYBUF, NULL, size);
}

/* ------------------------------------------------------------------ dispatcher */
static void execute(m4 *c) {
  if (c->cmdLen < 3) return;
  u16 cmd = (u16)(c->cmd[1] | c->cmd[2] << 8);
  const u8 *d = c->cmd + 3;
  u32 n = c->cmdLen - 3;
  c->commands++;
  if (c->netActive) net_poll(c);
  if (c->log) {
    char hex[64] = "";
    for (u32 i = 0; i < n && i < 16; i++) sprintf(hex + i * 3, "%02X ", d[i]);
    logf_(c, "cmd %04X len %u: %s", cmd, n, hex);
  }
  u8 *r = R(c);
  memset(r, 0, 16);
  hfile h;
  switch (cmd) {
  case C_OPEN: cmd_open(c, d, n); break;
  case C_READ:
  case C_READ2: cmd_read(c, cmd, d, n); break;
  case C_WRITE:
  case C_WRITE2: cmd_write(c, cmd, d, n); break;
  case C_CLOSE:
    if (n >= 1 && get_fd(c, d[0])) { close_fd(c, d[0]); reply_byte(c, cmd, 0); }
    else reply_byte(c, cmd, 0xFF);
    break;
  case C_SEEK:
    h = n >= 1 ? get_fd(c, d[0]) : 0;
    if (!h) { reply_byte(c, cmd, FR_INVALID_OBJECT); break; }
    reply_byte(c, cmd, hf_seek(h, n >= 5 ? (u64)(d[1] | d[2] << 8 | d[3] << 16 | (u32)d[4] << 24) : 0) ? FR_OK : FR_DISK_ERR);
    break;
  case C_EOF:
    h = n >= 1 ? get_fd(c, d[0]) : 0;
    reply_byte(c, cmd, (!h || hf_tell(h) >= hf_size(h)) ? 1 : 0);
    break;
  case C_FTELL:
  case C_FSIZE: {
    h = n >= 1 ? get_fd(c, d[0]) : 0;
    u32 x = !h ? 0 : (u32)(cmd == C_FTELL ? hf_tell(h) : hf_size(h));
    reply(c, cmd, &x, 4);
    break;
  }
  case C_CD: cmd_cd(c, d, n); break;
  case C_GETPATH: cmd_getpath(c); break;
  case C_DIRSETARGS: {
    char arg[600];
    u32 pos = 0;
    str_arg(d, n, &pos, arg, sizeof arg);
    if (!list_dir(c, arg)) { c->dirValid = 1; c->dirCount = c->dirPos = 0; }
    reply_byte(c, cmd, 0);
    break;
  }
  case C_READDIR: cmd_readdir(c, d, n); break;
  case C_FREE: {
    char s[64];
    u64 kk = host_free(c->root) / 1024;
    u32 k = kk > 0x7FFFFFFF ? 0x7FFFFFFF : (u32)kk;
    snprintf(s, sizeof s, "\r\n%uK free\r\n\r\n", k);
    reply_str(c, cmd, s);
    break;
  }
  case C_ERASEFILE:
  case C_MAKEDIR: cmd_name_op(c, cmd, d, n); break;
  case C_RENAME:
  case C_COPYFILE: cmd_two_names(c, cmd, d, n); break;
  case C_FSTAT: cmd_fstat(c, d, n); break;
  case C_TIME: {
    char s[32];
    time_t t = time(NULL);
    struct tm *tm = localtime(&t);
    strftime(s, sizeof s, "%H:%M:%S %Y-%m-%d", tm);
    reply_str(c, cmd, s);
    break;
  }
  case C_VERSION: reply_str(c, cmd, "RVM M4 emulation 1.0\r\n"); break;
  case C_NETSTAT: cmd_netstat(c); break;
  case C_NETRSSI: reply_byte(c, cmd, c->netOn ? 0xCE : 31); break; /* -50 dBm; 31 = no signal */
  case C_GETNETWORK: cmd_getnetwork(c); break;
  case C_SETNETWORK: cmd_setnetwork(c, d, n); break;
  case C_WIFIPOW:
    c->netOn = n >= 1 && d[0];
    if (!c->netOn) net_close_all(c);
    c->netChanged++;
    reply_byte(c, cmd, 0);
    break;
  case C_HTTPGET: cmd_httpget(c, d, n); break;
  case C_HTTPGETMEM: cmd_httpgetmem(c, d, n); break;
  case C_COPYBUF: cmd_copybuf(c, d, n); break;
  case C_NETSOCKET: case C_NETCONNECT: case C_NETCLOSE: case C_NETSEND:
  case C_NETBIND: case C_NETLISTEN: case C_NETACCEPT:
    cmd_socket(c, cmd, d, n);
    break;
  case C_NETRECV: cmd_recv(c, d, n); break;
  case C_NETHOSTIP: cmd_hostip(c, d, n); break;
  case C_CONFIG:
    if (n >= 1) {
      u32 off = d[0], len = n - 1;
      if (ROM_CONFIG + off + len > ROM_SOCKINFO) len = ROM_SOCKINFO - ROM_CONFIG - off;
      memcpy(c->rom + ROM_CONFIG + off, d + 1, len);
    }
    reply_byte(c, cmd, 0);
    break;
  case C_ROMWRITE:
    if (n >= 5 && d[4] == 0) {
      u32 off = d[0] | d[1] << 8, len = d[2] | d[3] << 8;
      if (len > n - 5) len = n - 5;
      if (off < 0x4000) {
        if (off + len > 0x4000) len = 0x4000 - off;
        memcpy(c->rom + off, d + 5, len);
      }
    }
    reply_byte(c, cmd, 0);
    break;
  case C_ROMSOFF: case C_NMIOFF: case C_RAMDISOFF: case C_M4OFF:
  case C_UPGRADE: case C_ROMSUPDATE:
    reply_byte(c, cmd, 0);
    break;
  case C_READSECTOR: case C_WRITESECTOR: case C_FORMATTRACK:
    reply_byte(c, cmd, FR_NOT_READY); /* no .dsk image mounted */
    break;
  case C_SDREAD: case C_SDWRITE: reply_byte(c, cmd, 3); break;
  default:
    logf_(c, "  unsupported command %04X", cmd);
    reply_byte(c, cmd, 0xFF);
    break;
  }
}

/* ------------------------------------------------------------------ RVM hooks */
static void patch_bank(m4 *c, void *m) {
  u8 gate = FIELD(u8, m, c->o.gate);
  u8 sel = FIELD(u8, m, c->o.romSel);
  if (!(gate & 8) && sel == c->slot) {
    FIELD(u8 **, m, c->o.bank)[3] = c->rom;
    FIELD(u8 **, m, c->o.bankD)[3] = c->romD;
  }
}

static void m4Mapper(void *m) {
  m4 *c = lookup(m);
  if (!c) return;
  if (c->prevMapper) c->prevMapper(m);
  patch_bank(c, m);
}

static void m4Reset(void *m, u32 hard) {
  m4 *c = lookup(m);
  if (!c) return;
  close_all(c);
  net_close_all(c);
  c->cmdLen = 0;
  c->dirValid = 0;
  if (hard) {
    memcpy(c->rom, c->image, sizeof c->rom);
    c->cwd[0] = 0;
  }
  logf_(c, "reset (%s)", hard ? "hard" : "soft");
  if (c->prevReset) c->prevReset(m, hard);
  patch_bank(c, m);
}

static int g_tagOff = 0xA8; /* z80->tag, set by m4Attach */

static void m4Out(void *z, u16 port, u8 v) {
  void *m = FIELD(void *, z, g_tagOff);
  m4 *c = lookup(m);
  if (c) {
    /* CPC programs wait for sockets by reading the socket table; the firmware's interrupt
       code (keyboard scan) makes OUTs all the time, so keep the table current from here */
    if (c->netActive) net_tick(c);
    u8 hi = (u8)(port >> 8);
    if (hi == 0xFE) {
      if (c->cmdLen < sizeof c->cmd) c->cmd[c->cmdLen++] = v;
    } else if (hi == 0xFC) {
      execute(c);
      c->cmdLen = 0;
    }
    if (c->prevOut) c->prevOut(z, port, v);
  }
}

/* ------------------------------------------------------------------ exports */
EXPORT void *m4Create(const char *romPath, const char *sdPath, int slot, const char *logPath, char *err, int errLen) {
  m4 *c = (m4 *)calloc(1, sizeof(m4));
  if (!c) { snprintf(err, errLen, "out of memory"); return NULL; }
  FILE *f = host_fopen(romPath, "rb");
  if (!f) { snprintf(err, errLen, "cannot open M4 ROM '%s'", romPath); free(c); return NULL; }
  size_t got = fread(c->image, 1, sizeof c->image, f);
  /* skip a 128-byte AMSDOS header if the file has one */
  if (got == sizeof c->image) {
    u8 extra[128];
    size_t more = fread(extra, 1, sizeof extra, f);
    if (more == 128) {
      memmove(c->image, c->image + 128, sizeof c->image - 128);
      memcpy(c->image + sizeof c->image - 128, extra, 128);
    }
  }
  fclose(f);
  if (got < 0x4000) { snprintf(err, errLen, "M4 ROM '%s' is too small (%u bytes)", romPath, (unsigned)got); free(c); return NULL; }
  memcpy(c->rom, c->image, sizeof c->rom);
  if (!norm_root(sdPath, c->root, sizeof c->root)) {
    snprintf(err, errLen, "SD folder path is too long");
    free(c);
    return NULL;
  }
  host_mkdir(c->root);
  if (!host_isdir(c->root)) {
    snprintf(err, errLen, "SD folder '%s' does not exist and could not be created", sdPath);
    free(c);
    return NULL;
  }
  c->slot = slot;
  for (int s = 0; s < NSOCK; s++) c->sock[s].fd = NO_SOCK;
  if (logPath && logPath[0]) c->log = host_fopen(logPath, "a");
  logf_(c, "m4Create rom=%s sd=%s slot=%d", romPath, sdPath, slot);
  return c;
}

EXPORT int m4Attach(void *ctx, void *machine, const m4Offsets *o) {
  m4 *c = (m4 *)ctx;
  if (!c || !machine) return 0;
  void *z = FIELD(void *, machine, o->z80);
  if (lookup(machine) == c && FIELD(z80out, z, o->outF) == m4Out) return 1; /* already hooked */
  /* RVM rebuilds the C machine whenever devices change: reuse this board's slot, or the
     slot of a machine that was re-created at the same address, before taking a free one */
  int i;
  for (i = 0; i < MAX_INST && g_inst[i].ctx != c; i++) ;
  if (i == MAX_INST)
    for (i = 0; i < MAX_INST && g_inst[i].machine != machine; i++) ;
  if (i == MAX_INST)
    for (i = 0; i < MAX_INST && g_inst[i].machine; i++) ;
  for (int j = 0; j < MAX_INST; j++) /* drop any other board's stale claim on this address */
    if (j != i && g_inst[j].machine == machine) g_inst[j].machine = NULL;
  if (i == MAX_INST) return 0;
  c->o = *o;
  g_tagOff = o->tag;
  c->machine = machine;
  g_inst[i].machine = machine;
  g_inst[i].ctx = c;
  c->prevOut = FIELD(z80out, z, o->outF);
  FIELD(z80out, z, o->outF) = m4Out;
  c->prevMapper = FIELD(mAction, machine, o->mapper);
  FIELD(mAction, machine, o->mapper) = m4Mapper;
  c->prevReset = FIELD(mReset, machine, o->reset);
  FIELD(mReset, machine, o->reset) = m4Reset;
  patch_bank(c, machine);
  logf_(c, "attached to machine %p (z80 %p)", machine, z);
  return 1;
}

EXPORT u32 m4Commands(void *ctx) { return ctx ? ((m4 *)ctx)->commands : 0; }

/* State for RVM snapshots: the board's RAM-backed ROM (config at &F400, ROMWRITE patches)
   and the current SD directory. RVM restores CPC RAM from its snapshot, and the M4 ROM
   keeps pointers into that RAM in its config area, so both must be restored together. */
EXPORT int m4GetState(void *ctx, u8 *buf, int len) {
  m4 *c = (m4 *)ctx;
  if (!c || len < (int)sizeof c->rom) return 0;
  memcpy(buf, c->rom, sizeof c->rom);
  return (int)sizeof c->rom;
}
EXPORT void m4SetState(void *ctx, const u8 *buf, int len) {
  m4 *c = (m4 *)ctx;
  if (!c || len != (int)sizeof c->rom) return;
  memcpy(c->rom, buf, sizeof c->rom);
  net_close_all(c); /* connections are not part of a snapshot */
  logf_(c, "state restored");
}
EXPORT int m4GetCwd(void *ctx, char *buf, int len) {
  m4 *c = (m4 *)ctx;
  if (!c || len < 1) return 0;
  snprintf(buf, len, "%s", c->cwd);
  return (int)strlen(buf);
}
/* The saved directory may come from the other platform: accept either separator */
EXPORT void m4SetCwd(void *ctx, const char *cwd) {
  m4 *c = (m4 *)ctx;
  if (!c || !cwd || strlen(cwd) >= PATHLEN / 2) return;
  char w[PATHLEN], full[PATHLEN];
  strcpy(w, cwd);
  for (char *s = w; *s; s++)
    if (is_sep(*s)) *s = SEP;
  if (strstr(w, "..") || strchr(w, ':')) return;
  char *p = w;
  while (*p == SEP) p++;
  join(full, c->root, p);
  if (host_isdir(full)) strcpy(c->cwd, p);
}

/* Change the SD card folder: closes open files and goes back to the root. */
EXPORT int m4SetSd(void *ctx, const char *sdPath) {
  m4 *c = (m4 *)ctx;
  char w[PATHLEN / 2];
  if (!c || !sdPath || !sdPath[0] || !norm_root(sdPath, w, sizeof w)) return 0;
  host_mkdir(w);
  if (!host_isdir(w)) return 0;
  close_all(c);
  strcpy(c->root, w);
  c->cwd[0] = 0;
  c->dirValid = 0;
  logf_(c, "sd folder now %s", sdPath);
  return 1;
}

EXPORT void m4SetNet(void *ctx, int on, const char *name, const char *ssid, const char *pw) {
  m4 *c = (m4 *)ctx;
  if (!c) return;
  c->netOn = on ? 1 : 0;
  if (!on) net_close_all(c);
  if (name) copy_field(c->netName, sizeof c->netName, name, (int)strlen(name));
  if (ssid) copy_field(c->ssid, sizeof c->ssid, ssid, (int)strlen(ssid));
  if (pw) copy_field(c->pw, sizeof c->pw, pw, (int)strlen(pw));
}

/* Current settings (the CPC can change them with |NETSET); returns the change counter. */
EXPORT u32 m4GetNet(void *ctx, int *on, char *name, char *ssid, char *pw) {
  m4 *c = (m4 *)ctx;
  if (!c) return 0;
  *on = c->netOn;
  strcpy(name, c->netName);
  strcpy(ssid, c->ssid);
  strcpy(pw, c->pw);
  return c->netChanged;
}

#ifdef _WIN32
BOOL WINAPI DllMain(HINSTANCE h, DWORD r, LPVOID p) { (void)h; (void)r; (void)p; return TRUE; }
#endif
