/* sfnkx.c: Native Instruments Kontakt .nkx sample archives, indexed by sibling .nkc files.
   Full (non-Player) libraries store plain audio payloads in a 31-byte container; those are read here.
   Protected resources need the optional local-only decryption include (not part of this source tree). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <windows.h>
#include "sfnkx.h"
#define SFNKX_WP        2048
#define SFNKX_MAX_NKC   (16u << 20)
#define SFNKX_MAX_NICNT (8u << 20)
#define SFNKX_CACHE     8
#define SFNKX_MAX_SAMPLE (1u << 30)

/* ---- small helpers ---- */
static int widen_path(const char *s, wchar_t *w, int cap) {
  if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, w, cap) &&
      !MultiByteToWideChar(CP_ACP, 0, s, -1, w, cap)) return 0;
  return 1;
}
static const wchar_t *base_w(const wchar_t *p) {
  const wchar_t *b = p, *q;
  for (q = p; *q; q++) if (*q == L'\\' || *q == L'/') b = q + 1;
  return b;
}
static void dir_w(const wchar_t *p, wchar_t *out, int cap) {
  const wchar_t *slash = NULL, *q;
  size_t n;
  for (q = p; *q; q++) if (*q == L'\\' || *q == L'/') slash = q;
  n = slash ? (size_t)(slash - p) : 0;
  if (n >= (size_t)cap) n = (size_t)cap - 1;
  memcpy(out, p, n * sizeof(wchar_t)); out[n] = 0;
}
static void trim_dir(wchar_t *d) {
  size_t n = wcslen(d);
  while (n && (d[n - 1] == L'\\' || d[n - 1] == L'/')) d[--n] = 0;
}
static const unsigned char *mem_find(const unsigned char *h, size_t n, const unsigned char *needle, size_t m) {
  size_t i;
  if (!m || n < m) return NULL;
  for (i = 0; i + m <= n; i++) if (!memcmp(h + i, needle, m)) return h + i;
  return NULL;
}
static int read_all_w(const wchar_t *path, unsigned char **out, size_t *outlen, size_t maxbytes) {
  FILE *fp = NULL; long long n; unsigned char *b;
  fp = _wfopen(path, L"rb");
  if (!fp) return 0;
  _fseeki64(fp, 0, SEEK_END); n = _ftelli64(fp); _fseeki64(fp, 0, SEEK_SET);
  if (n < 0 || (unsigned long long)n > maxbytes) { fclose(fp); return 0; }
  b = malloc(n > 0 ? (size_t)n : 1);
  if (!b) { fclose(fp); return 0; }
  if (n > 0 && fread(b, 1, (size_t)n, fp) != (size_t)n) { free(b); fclose(fp); return 0; }
  fclose(fp);
  *out = b; *outlen = (size_t)n;
  return 1;
}

#if defined(__has_include)
# if __has_include("sfnkx_decrypt.inc")
#  include "sfnkx_decrypt.inc"
#  define SFNKX_LOCAL_DECRYPT 1
# endif
#endif
#ifndef SFNKX_LOCAL_DECRYPT
static int nkx_decrypt_buf(const wchar_t *start_dir, unsigned char *buf, size_t len, char *err, int ecap) {
  (void)start_dir; (void)buf; (void)len;
  if (ecap > 0) snprintf(err, (size_t)ecap, "protected resources aren't supported in this build");
  return 0;
}
int sf_ni_decrypt_subtree(const wchar_t *nki_dir, unsigned char *buf, size_t len, char *err, int ecap) {
  return nkx_decrypt_buf(nki_dir, buf, len, err, ecap);
}
#endif

/* ---- .nkx virtual paths and .nkc indexes ---- */
int sf_nkx_split_w(const wchar_t *path, wchar_t *archive, int acap, const wchar_t **inner) {
  const wchar_t *p;
  if (!path) return 0;
  for (p = path; *p; p++) {
    if (*p == L'.' && !_wcsnicmp(p, L".nkx", 4) && p[4] && p[4] != L'\\' && p[4] != L'/') {
      size_t n = (size_t)(p - path) + 4;
      if (n >= (size_t)acap) return 0;
      memcpy(archive, path, n * sizeof(wchar_t)); archive[n] = 0;
      if (inner) *inner = p + 4;
      return 1;
    }
  }
  return 0;
}
int sf_nkx_is_virtual_w(const wchar_t *path) {
  wchar_t arch[SFNKX_WP];
  return sf_nkx_split_w(path, arch, SFNKX_WP, NULL);
}
int sf_nkx_is_virtual(const char *path) {
  wchar_t w[SFNKX_WP];
  if (!path || !widen_path(path, w, SFNKX_WP)) return 0;
  return sf_nkx_is_virtual_w(w);
}
int sf_nkx_stat_utf8(const char *path, uint64_t *size, uint64_t *mtime) {
  wchar_t w[SFNKX_WP], arch[SFNKX_WP]; WIN32_FILE_ATTRIBUTE_DATA a;
  if (!path || !widen_path(path, w, SFNKX_WP) || !sf_nkx_split_w(w, arch, SFNKX_WP, NULL)) return 0;
  if (!GetFileAttributesExW(arch, GetFileExInfoStandard, &a) || (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return 0;
  if (size) *size = ((uint64_t)a.nFileSizeHigh << 32) | a.nFileSizeLow;
  if (mtime) *mtime = ((uint64_t)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
  return 1;
}

typedef struct { int used; wchar_t path[SFNKX_WP]; unsigned char *data; size_t len, first; } NkcCache;
static NkcCache g_nkc[SFNKX_CACHE];
static int g_nkc_next;
static SRWLOCK g_nkc_lock = SRWLOCK_INIT;

static const unsigned char *mem_find_utf16_ci(const unsigned char *d, size_t n, const char *ascii) {
  size_t m = strlen(ascii), i, k;
  if (!m || n < m * 2) return NULL;
  for (i = 0; i + m * 2 <= n; i++) {
    for (k = 0; k < m; k++) {
      unsigned c = d[i + k * 2] | (unsigned)d[i + k * 2 + 1] << 8;
      unsigned want = (unsigned char)ascii[k];
      if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
      if (want >= 'A' && want <= 'Z') want += 'a' - 'A';
      if (c != want) break;
    }
    if (k == m) return d + i;
  }
  return NULL;
}
static size_t nkc_samples_at(const unsigned char *d, size_t n) {
  static const unsigned char pat[14] = {'S',0,'a',0,'m',0,'p',0,'l',0,'e',0,'s',0};
  const unsigned char *q = mem_find(d, n, pat, sizeof pat);
  if (!q) q = mem_find_utf16_ci(d, n, "samples");
  return q ? (size_t)(q - d) + sizeof pat : (size_t)-1;
}
/* .nkx entries in full (non-Player) libraries are plain audio in a container; protected ones are XORed */
static int nkx_plain_audio(const unsigned char *b, size_t n) {
  if (n >= 8 && b[0] == 0x01 && b[1] == 0xA8 && b[2] == 0x9E && b[3] == 0xD6 &&
      (b[4] == 0x30 || b[4] == 0x31) && b[5] == 0x01 && !b[6] && !b[7]) return 1;
  if (n >= 4 && (!memcmp(b, "RIFF", 4) || !memcmp(b, "RF64", 4) || !memcmp(b, "fLaC", 4) ||
                 !memcmp(b, "OggS", 4) || !memcmp(b, "FORM", 4) || !memcmp(b, "caff", 4))) return 1;
  return 0;
}
static uint32_t rd32(const unsigned char *p) {
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static int nkc_lookup(const unsigned char *d, size_t n, size_t first, const wchar_t *name, uint32_t *ox, uint32_t *oy) {
  size_t p;
  if (first == (size_t)-1) return 0;
  p = first;
  while (p + 24 <= n) {
    uint32_t x = rd32(d + p), y = rd32(d + p + 4), nl = rd32(d + p + 20);
    wchar_t rec[1025];
    if (nl == 0 || nl > 1024 || p + 24 + (size_t)nl * 2 > n) break;
    memcpy(rec, d + p + 24, (size_t)nl * 2); rec[nl] = 0;
    if (!_wcsicmp(rec, name) || !_wcsicmp(base_w(rec), name)) {
      *ox = x; *oy = y; return 1;
    }
    p += 24 + (size_t)nl * 2;
  }
  return 0;
}
static int nkc_find(const wchar_t *nkc_path, const wchar_t *name, uint32_t *x, uint32_t *y, char *err, int ecap) {
  NkcCache *nc = NULL; int i, ok = 0;
  AcquireSRWLockExclusive(&g_nkc_lock);
  for (i = 0; i < SFNKX_CACHE; i++)
    if (g_nkc[i].used && !_wcsicmp(g_nkc[i].path, nkc_path)) { nc = &g_nkc[i]; break; }
  if (!nc) {
    unsigned char *d = NULL; size_t n = 0;
    if (read_all_w(nkc_path, &d, &n, SFNKX_MAX_NKC)) {
      nc = &g_nkc[g_nkc_next++ % SFNKX_CACHE];
      free(nc->data);
      nc->used = 1; wcsncpy(nc->path, nkc_path, SFNKX_WP - 1); nc->path[SFNKX_WP - 1] = 0;
      nc->data = d; nc->len = n; nc->first = nkc_samples_at(d, n);
    }
  }
  if (nc) ok = nkc_lookup(nc->data, nc->len, nc->first, name, x, y);
  ReleaseSRWLockExclusive(&g_nkc_lock);
  if (!ok) snprintf(err, (size_t)ecap, "its sample index (%ls) wasn't found", base_w(nkc_path));
  return ok;
}
static int nkx_entry(const wchar_t *path, uint32_t *x, uint32_t *y, wchar_t *archive, int acap, char *err, int ecap) {
  wchar_t arch[SFNKX_WP], nkc[SFNKX_WP];
  const wchar_t *inner = NULL;
  size_t n;
  if (!sf_nkx_split_w(path, arch, SFNKX_WP, &inner)) { snprintf(err, (size_t)ecap, "it isn't an .nkx sample path"); return 0; }
  if (archive) { wcsncpy(archive, arch, (size_t)acap - 1); archive[acap - 1] = 0; }
  wcsncpy(nkc, arch, SFNKX_WP - 1); nkc[SFNKX_WP - 1] = 0;
  n = wcslen(nkc);
  if (n < 4) { snprintf(err, (size_t)ecap, "its .nkx archive path is bad"); return 0; }
  nkc[n - 1] = L'c';
  return nkc_find(nkc, base_w(inner), x, y, err, ecap);
}
int sf_nkx_read_header_w(const wchar_t *path, unsigned char *buf, size_t n, size_t *got) {
  uint32_t x, y; wchar_t arch[SFNKX_WP], d[SFNKX_WP]; char err[160];
  FILE *fp; size_t want; int ok;
  if (!nkx_entry(path, &x, &y, arch, SFNKX_WP, err, sizeof err)) return 0;
  fp = _wfopen(arch, L"rb");
  if (!fp) return 0;
  want = n < (size_t)y ? n : (size_t)y;
  if (_fseeki64(fp, (long long)x + 31LL, SEEK_SET) || (want && fread(buf, 1, want, fp) != want)) { fclose(fp); return 0; }
  fclose(fp);
  if (nkx_plain_audio(buf, want)) ok = 1;
  else {
    dir_w(arch, d, SFNKX_WP);
    ok = nkx_decrypt_buf(d, buf, want, err, sizeof err);
  }
  if (ok && got) *got = want;
  return ok;
}
unsigned char *sf_nkx_read_entry_utf8(const char *path, size_t *len, char *err, int ecap) {
  wchar_t w[SFNKX_WP], arch[SFNKX_WP], d[SFNKX_WP];
  uint32_t x, y; unsigned char *b; FILE *fp; char e2[160];
  if (!path || !widen_path(path, w, SFNKX_WP)) { snprintf(err, (size_t)ecap, "bad sample path"); return NULL; }
  if (!nkx_entry(w, &x, &y, arch, SFNKX_WP, err, ecap)) return NULL;
  if (y > SFNKX_MAX_SAMPLE) { snprintf(err, (size_t)ecap, "its sample is too big"); return NULL; }
  b = malloc(y ? (size_t)y : 1);
  if (!b) { snprintf(err, (size_t)ecap, "out of memory"); return NULL; }
  fp = _wfopen(arch, L"rb");
  if (!fp || _fseeki64(fp, (long long)x + 31LL, SEEK_SET) || (y && fread(b, 1, (size_t)y, fp) != (size_t)y)) {
    if (fp) fclose(fp);
    free(b); snprintf(err, (size_t)ecap, "it can't be read from %ls", base_w(arch)); return NULL;
  }
  fclose(fp);
  if (!nkx_plain_audio(b, (size_t)y)) {
    dir_w(arch, d, SFNKX_WP);
    if (!nkx_decrypt_buf(d, b, (size_t)y, e2, sizeof e2)) {
      free(b); snprintf(err, (size_t)ecap, "%s", e2); return NULL;
    }
  }
  if (len) *len = (size_t)y;
  return b;
}
