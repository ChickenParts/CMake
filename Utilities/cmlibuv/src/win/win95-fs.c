/* Win95 synchronous filesystem calls. Distributed under the libuv license,
 * see LICENSE. */
#include "uv.h"
#include "internal.h"

#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>

/* The Win95 MSVCRT entry point is absent from recent MinGW headers. */
extern unsigned long* __cdecl __doserrno(void);

static int uv__win95_fs_error(uv_fs_t* req, DWORD error) {
  req->sys_errno_ = error;
  req->result = error == ERROR_CALL_NOT_IMPLEMENTED
                  ? UV_ENOSYS : uv_translate_sys_error(error);
  return (int) req->result;
}


static void uv__win95_fs_init(uv_loop_t* loop, uv_fs_t* req,
                              uv_fs_type type, uv_fs_cb cb) {
  UV_REQ_INIT(req, UV_FS);
  req->loop = loop;
  req->fs_type = type;
  req->cb = cb;
  req->path = NULL;
  req->ptr = NULL;
  req->result = 0;
  req->sys_errno_ = 0;
}


static int uv__win95_fs_prepare(uv_loop_t* loop, uv_fs_t* req,
                                 uv_fs_type type, const char* path,
                                 uv_fs_cb cb, char** ansi) {
  int err;
  uv__win95_fs_init(loop, req, type, cb);
  if (cb != NULL)
    return uv__win95_fs_error(req, ERROR_CALL_NOT_IMPLEMENTED);
  if (path == NULL)
    return uv__win95_fs_error(req, ERROR_INVALID_PARAMETER);
  req->path = uv__strdup(path);
  if (req->path == NULL)
    return uv__win95_fs_error(req, ERROR_NOT_ENOUGH_MEMORY);
  err = uv__win95_ansi(path, ansi);
  if (err != 0) {
    req->result = err;
    req->sys_errno_ = err == UV_ENOMEM ? ERROR_NOT_ENOUGH_MEMORY
                                      : ERROR_NO_UNICODE_TRANSLATION;
  }
  return err;
}


void uv_fs_req_cleanup(uv_fs_t* req) {
  uv__free((char*) req->path);
  req->path = NULL;
  req->ptr = NULL;
}


int uv_fs_get_system_error(const uv_fs_t* req) {
  return req->sys_errno_;
}


int uv_fs_open(uv_loop_t* loop, uv_fs_t* req, const char* path, int flags,
               int mode, uv_fs_cb cb) {
  const int supported = _O_RDONLY | _O_WRONLY | _O_RDWR | _O_APPEND |
                        _O_CREAT | _O_EXCL | _O_TRUNC | _O_BINARY |
                        _O_RANDOM | _O_SEQUENTIAL | _O_NOINHERIT |
                        _O_SHORT_LIVED | _O_TEMPORARY;
  char* ansi;
  unsigned long* dos_error;
  unsigned long os_error;
  int err;
  int fd;

  err = uv__win95_fs_prepare(loop, req, UV_FS_OPEN, path, cb, &ansi);
  if (err != 0)
    return err;
  if ((flags & ~supported) != 0) {
    uv__free(ansi);
    return uv__win95_fs_error(req, ERROR_NOT_SUPPORTED);
  }

  dos_error = __doserrno();
  *dos_error = 0;
  fd = _open(ansi, flags | _O_BINARY | _O_NOINHERIT, mode);
  os_error = *dos_error;
  uv__free(ansi);
  if (fd < 0)
    return uv__win95_fs_error(req, os_error ? os_error : ERROR_INVALID_PARAMETER);
  req->result = fd;
  return fd;
}


static void uv__win95_fs_time(FILETIME value, uv_timespec_t* time) {
  const int64_t epoch = 116444736000000000LL;
  uint64_t ticks;
  int64_t unix_ticks;
  int64_t remainder;

  ticks = ((uint64_t) value.dwHighDateTime << 32) | value.dwLowDateTime;
  if (ticks == 0) {
    time->tv_sec = 0;
    time->tv_nsec = 0;
    return;
  }
  unix_ticks = (int64_t) ticks - epoch;
  time->tv_sec = unix_ticks / 10000000;
  remainder = unix_ticks % 10000000;
  if (remainder < 0) {
    --time->tv_sec;
    remainder += 10000000;
  }
  time->tv_nsec = (long) (remainder * 100);
}


int uv_fs_stat(uv_loop_t* loop, uv_fs_t* req, const char* path, uv_fs_cb cb) {
  WIN32_FIND_DATAA data;
  char full_path[MAX_PATH];
  char* ansi;
  HANDLE find;
  DWORD length;
  DWORD attributes;
  DWORD error;
  uv_stat_t* stat;
  int err;

  err = uv__win95_fs_prepare(loop, req, UV_FS_STAT, path, cb, &ansi);
  if (err != 0)
    return err;
  length = GetFullPathNameA(ansi, sizeof(full_path), full_path, NULL);
  error = GetLastError();
  uv__free(ansi);
  if (length == 0)
    return uv__win95_fs_error(req, error);
  if (length >= sizeof(full_path))
    return uv__win95_fs_error(req, ERROR_FILENAME_EXCED_RANGE);

  attributes = GetFileAttributesA(full_path);
  if (attributes == INVALID_FILE_ATTRIBUTES)
    return uv__win95_fs_error(req, GetLastError());
  while (length > 3 && (full_path[length - 1] == '\\' ||
                        full_path[length - 1] == '/'))
    full_path[--length] = 0;

  memset(&data, 0, sizeof(data));
  find = FindFirstFileA(full_path, &data);
  if (find == INVALID_HANDLE_VALUE) {
    error = GetLastError();
    /* A volume root has attributes but no directory entry of its own. */
    if (!(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND &&
         error != ERROR_NO_MORE_FILES))
      return uv__win95_fs_error(req, error);
  } else {
    FindClose(find);
  }

  stat = &req->statbuf;
  memset(stat, 0, sizeof(*stat));
  stat->st_nlink = 1;
  stat->st_mode = attributes & FILE_ATTRIBUTE_DIRECTORY ? _S_IFDIR : _S_IFREG;
  stat->st_mode |= 0444;
  if (!(attributes & FILE_ATTRIBUTE_READONLY))
    stat->st_mode |= 0222;
  if (attributes & FILE_ATTRIBUTE_DIRECTORY)
    stat->st_mode |= 0111;
  else
    stat->st_size = ((uint64_t) data.nFileSizeHigh << 32) | data.nFileSizeLow;
  uv__win95_fs_time(data.ftCreationTime, &stat->st_birthtim);
  uv__win95_fs_time(data.ftLastAccessTime, &stat->st_atim);
  uv__win95_fs_time(data.ftLastWriteTime, &stat->st_mtim);
  stat->st_ctim = stat->st_mtim;
  req->ptr = stat;
  return 0;
}


int uv_fs_realpath(uv_loop_t* loop, uv_fs_t* req, const char* path,
                    uv_fs_cb cb) {
  (void) path;
  uv__win95_fs_init(loop, req, UV_FS_REALPATH, cb);
  /* GetFullPathNameA cannot resolve aliases such as SUBST drive letters. */
  return uv__win95_fs_error(req, ERROR_CALL_NOT_IMPLEMENTED);
}


int uv_fs_link(uv_loop_t* loop, uv_fs_t* req, const char* path,
               const char* new_path, uv_fs_cb cb) {
  (void) path;
  (void) new_path;
  uv__win95_fs_init(loop, req, UV_FS_LINK, cb);
  return uv__win95_fs_error(req, ERROR_NOT_SUPPORTED);
}


int uv_fs_symlink(uv_loop_t* loop, uv_fs_t* req, const char* path,
                  const char* new_path, int flags, uv_fs_cb cb) {
  (void) path;
  (void) new_path;
  (void) flags;
  uv__win95_fs_init(loop, req, UV_FS_SYMLINK, cb);
  return uv__win95_fs_error(req, ERROR_NOT_SUPPORTED);
}
