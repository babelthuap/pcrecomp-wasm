#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/stat.h>
#include <dirent.h>

typedef struct {
    char url[256];
    uint32_t w, h, fps_num, fps_den, frames;
} hle_vfs_video_info_t;

typedef struct {
    uint32_t id;
    char url[256];
    uint32_t real_size, duration_ms, rate, ch, bitrate;
} hle_vfs_music_info_t;

#ifdef __EMSCRIPTEN__
int  hle_vfs_init(const char *manifest_json, size_t manifest_len,
                  const char *initial_saves_json, size_t saves_len);
void hle_vfs_overlay_notify(const char *rel_path, uint32_t size, int deleted);
int  hle_vfs_lookup_video(const char *guest_or_host_path, hle_vfs_video_info_t *out);
int  hle_vfs_lookup_music(const char *guest_or_host_path, hle_vfs_music_info_t *out);
int  hle_vfs_is_vfs_path(const char *path);
int  hle_vfs_resolve_host_path(const char *path, char *out, size_t cap);
int      hle_vfs_open(const char *path, int flags, ...);
int      hle_vfs_close(int fd);
int      hle_vfs_dup(int fd);
ssize_t  hle_vfs_read(int fd, void *buf, size_t n);
ssize_t  hle_vfs_pread(int fd, void *buf, size_t n, off_t off);
ssize_t  hle_vfs_write(int fd, const void *buf, size_t n);
off_t    hle_vfs_lseek(int fd, off_t off, int whence);
int      hle_vfs_fstat(int fd, struct stat *st);
int      hle_vfs_stat(const char *path, struct stat *st);
int      hle_vfs_access(const char *path, int mode);
int      hle_vfs_ftruncate(int fd, off_t len);
int      hle_vfs_mkdir(const char *path, mode_t mode);
int      hle_vfs_rmdir(const char *path);
int      hle_vfs_unlink(const char *path);
int      hle_vfs_rename(const char *oldp, const char *newp);
char    *hle_vfs_realpath(const char *path, char *resolved);
int      hle_vfs_chdir(const char *path);
char    *hle_vfs_getcwd(char *buf, size_t sz);
DIR     *hle_vfs_opendir(const char *path);
struct dirent *hle_vfs_readdir(DIR *d);
int      hle_vfs_closedir(DIR *d);
FILE    *hle_vfs_fopen(const char *path, const char *mode);
int      hle_vfs_fclose(FILE *f);
size_t   hle_vfs_fread(void *ptr, size_t sz, size_t nm, FILE *f);
size_t   hle_vfs_fwrite(const void *ptr, size_t sz, size_t nm, FILE *f);
int      hle_vfs_fseek(FILE *f, long off, int whence);
long     hle_vfs_ftell(FILE *f);
void     hle_vfs_rewind(FILE *f);
int      hle_vfs_fflush(FILE *f);
char    *hle_vfs_fgets(char *s, int n, FILE *f);
int      hle_vfs_fputs(const char *s, FILE *f);

#ifndef HLE_VFS_IMPL
/* Function-like macros so struct tags (struct stat), local vars (access, write),
 * and field names are never clobbered. */
#define open(...)               hle_vfs_open(__VA_ARGS__)
#define close(fd)               hle_vfs_close((fd))
#define dup(fd)                 hle_vfs_dup((fd))
#define read(fd, b, n)          hle_vfs_read((fd), (b), (n))
#define pread(fd, b, n, o)      hle_vfs_pread((fd), (b), (n), (o))
#define write(fd, b, n)         hle_vfs_write((fd), (b), (n))
#define lseek(fd, o, w)         hle_vfs_lseek((fd), (o), (w))
#define fstat(fd, s)            hle_vfs_fstat((fd), (s))
#define stat(p, s)              hle_vfs_stat((p), (s))
#define access(p, m)            hle_vfs_access((p), (m))
#define ftruncate(fd, l)        hle_vfs_ftruncate((fd), (l))
#define mkdir(p, m)             hle_vfs_mkdir((p), (m))
#define rmdir(p)                hle_vfs_rmdir((p))
#define unlink(p)               hle_vfs_unlink((p))
#define rename(o, n)            hle_vfs_rename((o), (n))
#define realpath(p, r)          hle_vfs_realpath((p), (r))
#define chdir(p)                hle_vfs_chdir((p))
#define getcwd(b, s)            hle_vfs_getcwd((b), (s))
#define opendir(p)              hle_vfs_opendir((p))
#define readdir(d)              hle_vfs_readdir((d))
#define closedir(d)             hle_vfs_closedir((d))
#define fopen(p, m)             hle_vfs_fopen((p), (m))
#define fclose(f)               hle_vfs_fclose((f))
#define fread(p, s, n, f)       hle_vfs_fread((p), (s), (n), (f))
#define fwrite(p, s, n, f)      hle_vfs_fwrite((p), (s), (n), (f))
#define fseek(f, o, w)          hle_vfs_fseek((f), (o), (w))
#define ftell(f)                hle_vfs_ftell((f))
#define rewind(f)               hle_vfs_rewind((f))
#define fflush(f)               hle_vfs_fflush((f))
#define fgets(s, n, f)          hle_vfs_fgets((s), (n), (f))
#define fputs(s, f)             hle_vfs_fputs((s), (f))
#endif
#endif /* __EMSCRIPTEN__ */
