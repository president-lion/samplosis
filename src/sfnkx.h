#pragma once
/* Native Instruments Kontakt resources: samples inside .nkx archives indexed by sibling .nkc files. */
#include <stddef.h>
#include <stdint.h>
#include <wchar.h>

int sf_nkx_is_virtual(const char *path);
int sf_nkx_is_virtual_w(const wchar_t *path);
/* Split a virtual sample path like ...\Voice.nkxSamples\X.ncw into archive "...\Voice.nkx" and inner
   "Samples\X.ncw". 1 when path names an .nkx entry, 0 otherwise. */
int sf_nkx_split_w(const wchar_t *path, wchar_t *archive, int acap, const wchar_t **inner);
/* Size and modified time of the .nkx archive a virtual sample path names (for the sample and probe caches). */
int sf_nkx_stat_utf8(const char *path, uint64_t *size, uint64_t *mtime);
/* Read up to n payload bytes of a virtual sample (from its entry in the .nkx archive). */
int sf_nkx_read_header_w(const wchar_t *path, unsigned char *buf, size_t n, size_t *got);
/* Read the whole payload of a virtual sample into a malloc'd buffer. */
unsigned char *sf_nkx_read_entry_utf8(const char *path, size_t *len, char *err, int ecap);
/* Read a protected NKI preset subtree stream; returns 0 when protected resources aren't supported. */
int sf_ni_decrypt_subtree(const wchar_t *nki_dir, unsigned char *buf, size_t len, char *err, int ecap);
/* Read a file from a Kontakt resource container monolith (.nkr). folder is a slash-separated path like
   "Resources/data" or "Resources/ir_samples"; name is matched case-insensitively (IR lookups also try without
   an extension and ignore a stored leading '+'). Returns malloc'd bytes, or NULL. */
unsigned char *sf_nkr_read_file(const char *nkr_path, const char *folder, const char *name,
                                int *outlen, char *err, int ecap);
