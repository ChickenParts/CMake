/* Win95 process and anonymous-pipe event loop. Distributed under the
 * libuv license, see LICENSE. */
#include "uv.h"
#include "uv-common.h"
#include "heap-inl.h"
#include "internal.h"

#include <io.h>
#include <limits.h>
#include <signal.h>

#define UV__WIN95_POLL_MS 10

struct uv__win95_pipe_peer {
  struct uv__win95_pipe_peer* next;
  HANDLE process;
};

struct uv__win95_pipe_pair_s {
  struct uv__win95_pipe_peer* peers;
  unsigned int refs;
  int writer_open;
};

static void uv__win95_close_handle(HANDLE handle) {
  if (handle != NULL && handle != INVALID_HANDLE_VALUE)
    CloseHandle(handle);
}


static int uv__win95_duplicate(HANDLE source, HANDLE* target, BOOL inherit) {
  HANDLE self = GetCurrentProcess();
  if (!DuplicateHandle(self, source, self, target, 0, inherit,
                       DUPLICATE_SAME_ACCESS))
    return uv_translate_sys_error(GetLastError());
  return 0;
}

static void uv__win95_close_pipe_pair(uv_pipe_t* pipe) {
  struct uv__win95_pipe_pair_s* pair = pipe->win95_pair;
  struct uv__win95_pipe_peer* peer;

  if (pair == NULL)
    return;
  pipe->win95_pair = NULL;
  if (pipe->flags & UV_HANDLE_WRITABLE)
    pair->writer_open = 0;
  if (--pair->refs != 0)
    return;
  while ((peer = pair->peers) != NULL) {
    pair->peers = peer->next;
    CloseHandle(peer->process);
    uv__free(peer);
  }
  uv__free(pair);
}


int uv_loop_init(uv_loop_t* loop) {
  struct heap* timers;
  HANDLE wakeup;

  timers = uv__malloc(sizeof(*timers));
  if (timers == NULL)
    return UV_ENOMEM;
  wakeup = CreateEventA(NULL, FALSE, FALSE, NULL);
  if (wakeup == NULL) {
    int err = uv_translate_sys_error(GetLastError());
    uv__free(timers);
    return err;
  }
  memset(loop, 0, sizeof(*loop));
  loop->win95_wakeup = wakeup;
  InitializeCriticalSection(&loop->win95_async_lock);
  uv__queue_init(&loop->handle_queue);
  heap_init(timers);
  loop->timer_heap = timers;
  loop->time = GetTickCount();
  return 0;
}


void uv__loop_close(uv_loop_t* loop) {
  DeleteCriticalSection(&loop->win95_async_lock);
  CloseHandle(loop->win95_wakeup);
  uv__free(loop->timer_heap);
}


void uv_update_time(uv_loop_t* loop) {
  /* Extend the native, wrapping millisecond clock for libuv timers. */
  loop->time += (DWORD) (GetTickCount() - (DWORD) loop->time);
}


int uv_loop_alive(const uv_loop_t* loop) {
  return uv__has_active_handles(loop) || uv__has_active_reqs(loop) ||
         loop->endgame_handles != NULL;
}


int uv_backend_fd(const uv_loop_t* loop) {
  (void) loop;
  return -1;
}


int uv_backend_timeout(const uv_loop_t* loop) {
  struct uv__queue* q;
  const uv_handle_t* handle;
  unsigned int children;
  int timeout;

  if (loop->stop_flag || !uv_loop_alive(loop) || loop->endgame_handles != NULL ||
      loop->idle_handles != NULL)
    return 0;
  timeout = uv__next_timeout(loop);
  if (timeout >= 0 && timeout <= UV__WIN95_POLL_MS)
    return timeout;
  children = 1;  /* The async wake event also occupies a wait slot. */
  uv__queue_foreach(q, &loop->handle_queue) {
    handle = uv__queue_data(q, uv_handle_t, handle_queue);
    if (!uv__is_active(handle))
      continue;
    if (handle->type == UV_NAMED_PIPE ||
        (handle->type == UV_PROCESS && ++children > MAXIMUM_WAIT_OBJECTS))
      return UV__WIN95_POLL_MS;
  }
  return timeout;
}


int uv_is_active(const uv_handle_t* handle) {
  return uv__is_active(handle);
}


int uv_is_closing(const uv_handle_t* handle) {
  return uv__is_closing(handle);
}


void uv_close(uv_handle_t* handle, uv_close_cb cb) {
  if (uv__is_closing(handle)) {
    assert(0);
    return;
  }
  switch (handle->type) {
    case UV_TIMER:
      uv__timer_close((uv_timer_t*) handle);
      break;
    case UV_IDLE:
      uv_idle_stop((uv_idle_t*) handle);
      break;
    case UV_PREPARE:
      uv_prepare_stop((uv_prepare_t*) handle);
      break;
    case UV_CHECK:
      uv_check_stop((uv_check_t*) handle);
      break;
    case UV_ASYNC:
      EnterCriticalSection(&handle->loop->win95_async_lock);
      ((uv_async_t*) handle)->pending = -1;
      LeaveCriticalSection(&handle->loop->win95_async_lock);
      break;
    case UV_NAMED_PIPE: {
      uv_pipe_t* pipe = (uv_pipe_t*) handle;
      uv__win95_close_handle(pipe->handle);
      uv__win95_close_handle(pipe->win95_peer);
      uv__win95_close_pipe_pair(pipe);
      pipe->handle = INVALID_HANDLE_VALUE;
      pipe->win95_peer = NULL;
      break;
    }
    case UV_PROCESS: {
      uv_process_t* process = (uv_process_t*) handle;
      uv__win95_close_handle(process->process_handle);
      process->process_handle = INVALID_HANDLE_VALUE;
      break;
    }
    default:
      abort();
  }
  uv__handle_stop(handle);
  handle->flags |= UV_HANDLE_CLOSING;
  handle->close_cb = cb;
  handle->endgame_next = handle->loop->endgame_handles;
  handle->loop->endgame_handles = handle;
}


static void uv__win95_finish_closes(uv_loop_t* loop) {
  uv_handle_t* handle;
  uv_handle_t* next;
  handle = loop->endgame_handles;
  loop->endgame_handles = NULL;
  while (handle != NULL) {
    next = handle->endgame_next;
    uv__queue_remove(&handle->handle_queue);
    handle->flags |= UV_HANDLE_CLOSED;
    if (handle->close_cb != NULL)
      handle->close_cb(handle);
    handle = next;
  }
}


int uv_pipe_init(uv_loop_t* loop, uv_pipe_t* pipe, int ipc) {
  /* Preserve user data, as other libuv handle initializers do. */
  uv__handle_init(loop, (uv_handle_t*) pipe, UV_NAMED_PIPE);
  pipe->ipc = ipc;
  pipe->handle = INVALID_HANDLE_VALUE;
  pipe->win95_peer = NULL;
  pipe->win95_pair = NULL;
  pipe->write_queue_size = 0;
  pipe->alloc_cb = NULL;
  pipe->read_cb = NULL;
  pipe->stream.conn.shutdown_req = NULL;
  return 0;
}

int uv_win95_pipe_pair(uv_pipe_t* reader, uv_pipe_t* writer) {
  struct uv__win95_pipe_pair_s* pair;
  HANDLE read_end;
  HANDLE write_end;

  if (reader == NULL || writer == NULL || reader == writer ||
      reader->type != UV_NAMED_PIPE || writer->type != UV_NAMED_PIPE ||
      reader->loop != writer->loop || reader->ipc || writer->ipc ||
      uv__is_closing(reader) || uv__is_closing(writer))
    return UV_EINVAL;
  if (reader->handle != INVALID_HANDLE_VALUE ||
      writer->handle != INVALID_HANDLE_VALUE)
    return UV_EBUSY;

  pair = uv__calloc(1, sizeof(*pair));
  if (pair == NULL)
    return UV_ENOMEM;
  /* Neither endpoint is inheritable. uv_spawn duplicates only the endpoint
   * selected for the child's standard streams with inheritance enabled. */
  if (!CreatePipe(&read_end, &write_end, NULL, 0)) {
    int err = uv_translate_sys_error(GetLastError());
    uv__free(pair);
    return err;
  }
  pair->refs = 2;
  pair->writer_open = 1;
  reader->win95_pair = writer->win95_pair = pair;
  reader->handle = read_end;
  writer->handle = write_end;
  reader->flags |= UV_HANDLE_READABLE;
  writer->flags |= UV_HANDLE_WRITABLE;
  return 0;
}


int uv_fileno(const uv_handle_t* handle, uv_os_fd_t* fd) {
  const uv_pipe_t* pipe;

  if (handle->type != UV_NAMED_PIPE)
    return UV_EINVAL;
  pipe = (const uv_pipe_t*) handle;
  if (uv__is_closing(handle) || pipe->handle == INVALID_HANDLE_VALUE)
    return UV_EBADF;
  *fd = pipe->handle;
  return 0;
}


int uv__read_start(uv_stream_t* stream,
                   uv_alloc_cb alloc_cb,
                   uv_read_cb read_cb) {
  if (stream->type != UV_NAMED_PIPE)
    return UV_ENOTSUP;
  stream->alloc_cb = alloc_cb;
  stream->read_cb = read_cb;
  stream->flags |= UV_HANDLE_READING;
  uv__handle_start(stream);
  return 0;
}


int uv_read_stop(uv_stream_t* stream) {
  stream->flags &= ~UV_HANDLE_READING;
  uv__handle_stop(stream);
  return 0;
}


static int uv__win95_read_error(uv_pipe_t* pipe, DWORD err) {
  uv_buf_t buf = uv_buf_init(NULL, 0);
  uv_read_stop((uv_stream_t*) pipe);
  if (err == ERROR_BROKEN_PIPE || err == ERROR_HANDLE_EOF)
    pipe->flags &= ~UV_HANDLE_READABLE;
  pipe->read_cb((uv_stream_t*) pipe,
                err == ERROR_BROKEN_PIPE || err == ERROR_HANDLE_EOF
                    ? UV_EOF : uv_translate_sys_error(err),
                &buf);
  return 1;
}

static DWORD uv__win95_pipe_writer_status(uv_pipe_t* pipe) {
  struct uv__win95_pipe_pair_s* pair = pipe->win95_pair;
  struct uv__win95_pipe_peer** link;
  struct uv__win95_pipe_peer* peer;
  DWORD status;
  DWORD result;

  if (pair == NULL)
    return WaitForSingleObject(pipe->win95_peer, 0);

  /* Track the original endpoint and every child we hand a duplicate to.
   * A child can close its duplicate early or pass it on independently. */
  result = pair->writer_open ? WAIT_TIMEOUT : WAIT_OBJECT_0;
  link = &pair->peers;
  while ((peer = *link) != NULL) {
    status = WaitForSingleObject(peer->process, 0);
    if (status == WAIT_FAILED)
      return WAIT_FAILED;
    if (status == WAIT_OBJECT_0) {
      *link = peer->next;
      CloseHandle(peer->process);
      uv__free(peer);
    } else {
      result = WAIT_TIMEOUT;
      link = &peer->next;
    }
  }
  return result;
}


static int uv__win95_read_pipe(uv_pipe_t* pipe) {
  uv_buf_t buf;
  DWORD available;
  DWORD count;
  DWORD status;

  /* A closed empty Win95 pipe peeks exactly like an open empty pipe.
   * Sample the writers first so an empty peek after they exit means their
   * final bytes have already been drained. */
  status = uv__win95_pipe_writer_status(pipe);
  if (status == WAIT_FAILED)
    return uv__win95_read_error(pipe, GetLastError());

  if (!PeekNamedPipe(pipe->handle, NULL, 0, NULL, &available, NULL))
    return uv__win95_read_error(pipe, GetLastError());
  if (available == 0) {
    if (status == WAIT_OBJECT_0)
      return uv__win95_read_error(pipe, ERROR_HANDLE_EOF);
    return 0;
  }

  if (available > 65536)
    available = 65536;
  buf = uv_buf_init(NULL, 0);
  pipe->alloc_cb((uv_handle_t*) pipe, available, &buf);
  if (buf.base == NULL || buf.len == 0) {
    pipe->read_cb((uv_stream_t*) pipe, UV_ENOBUFS, &buf);
    return 1;
  }
  if (!ReadFile(pipe->handle, buf.base, buf.len < available ? buf.len : available,
                &count, NULL)) {
    DWORD err = GetLastError();
    uv_read_stop((uv_stream_t*) pipe);
    if (err == ERROR_BROKEN_PIPE || err == ERROR_HANDLE_EOF)
      pipe->flags &= ~UV_HANDLE_READABLE;
    pipe->read_cb((uv_stream_t*) pipe,
                  err == ERROR_BROKEN_PIPE || err == ERROR_HANDLE_EOF
                      ? UV_EOF : uv_translate_sys_error(err),
                  &buf);
    return 1;
  }
  pipe->read_cb((uv_stream_t*) pipe, count, &buf);
  return 1;
}


static int uv__win95_process_exit(uv_process_t* process) {
  DWORD status;
  DWORD exit_code;
  int64_t result;

  status = WaitForSingleObject(process->process_handle, 0);
  if (status == WAIT_TIMEOUT)
    return 0;
  if (status == WAIT_FAILED ||
      !GetExitCodeProcess(process->process_handle, &exit_code))
    result = uv_translate_sys_error(GetLastError());
  else
    result = exit_code;
  CloseHandle(process->process_handle);
  process->process_handle = INVALID_HANDLE_VALUE;
  uv__handle_stop(process);
  if (process->exit_cb != NULL)
    process->exit_cb(process, result, process->exit_signal);
  return 1;
}


int uv_async_init(uv_loop_t* loop, uv_async_t* handle, uv_async_cb cb) {
  uv__handle_init(loop, (uv_handle_t*) handle, UV_ASYNC);
  handle->pending = 0;
  handle->async_cb = cb;
  uv__handle_start(handle);
  return 0;
}


int uv_async_send(uv_async_t* handle) {
  uv_loop_t* loop = handle->loop;
  int err;

  err = 0;
  EnterCriticalSection(&loop->win95_async_lock);
  if (handle->pending == 0) {
    handle->pending = 1;
    if (!SetEvent(loop->win95_wakeup)) {
      err = uv_translate_sys_error(GetLastError());
      handle->pending = 0;
    }
  }
  LeaveCriticalSection(&loop->win95_async_lock);
  return err;
}


static int uv__win95_async_dispatch(uv_async_t* handle) {
  uv_loop_t* loop = handle->loop;
  int pending;

  EnterCriticalSection(&loop->win95_async_lock);
  pending = handle->pending == 1;
  if (pending)
    handle->pending = 0;
  LeaveCriticalSection(&loop->win95_async_lock);
  if (pending && handle->async_cb != NULL)
    handle->async_cb(handle);
  return pending;
}


static int uv__win95_poll(uv_loop_t* loop) {
  struct uv__queue* q;
  struct uv__queue* last;
  uv_handle_t* handle;
  int progress;

  last = loop->handle_queue.prev;
  progress = 0;
  uv__queue_foreach(q, &loop->handle_queue) {
    handle = uv__queue_data(q, uv_handle_t, handle_queue);
    if (uv__is_active(handle)) {
      if (handle->type == UV_NAMED_PIPE)
        progress |= uv__win95_read_pipe((uv_pipe_t*) handle);
      else if (handle->type == UV_PROCESS)
        progress |= uv__win95_process_exit((uv_process_t*) handle);
      else if (handle->type == UV_ASYNC)
        progress |= uv__win95_async_dispatch((uv_async_t*) handle);
    }
    if (q == last)
      break;
  }
  return progress;
}


static void uv__win95_wait(uv_loop_t* loop, DWORD timeout) {
  HANDLE children[MAXIMUM_WAIT_OBJECTS];
  struct uv__queue* q;
  DWORD count;
  uv_handle_t* handle;

  count = 1;
  children[0] = loop->win95_wakeup;
  uv__queue_foreach(q, &loop->handle_queue) {
    handle = uv__queue_data(q, uv_handle_t, handle_queue);
    if (!uv__is_active(handle))
      continue;
    if (handle->type == UV_PROCESS && count < MAXIMUM_WAIT_OBJECTS)
      children[count++] = ((uv_process_t*) handle)->process_handle;
  }
  if (timeout == 0)
    return;
  if (WaitForMultipleObjects(count, children, FALSE, timeout) == WAIT_FAILED)
    uv_fatal_error(GetLastError(), "WaitForMultipleObjects");
}


int uv_run(uv_loop_t* loop, uv_run_mode mode) {
  int progress;

  uv_update_time(loop);
  if (mode == UV_RUN_DEFAULT && uv_loop_alive(loop) && !loop->stop_flag)
    uv__run_timers(loop);
  while (uv_loop_alive(loop) && !loop->stop_flag) {
    uv__idle_invoke(loop);
    uv__prepare_invoke(loop);
    progress = uv__win95_poll(loop);
    if (!progress && mode != UV_RUN_NOWAIT)
      uv__win95_wait(loop, (DWORD) uv_backend_timeout(loop));
    if (!progress)
      uv__win95_poll(loop);
    uv__check_invoke(loop);
    uv__win95_finish_closes(loop);
    uv_update_time(loop);
    uv__run_timers(loop);
    if (mode != UV_RUN_DEFAULT)
      break;
  }
  loop->stop_flag = 0;
  return uv_loop_alive(loop);
}


int uv__win95_ansi(const char* utf8, char** result) {
  WCHAR* wide;
  WCHAR* roundtrip;
  char* ansi;
  const unsigned char* p;
  ssize_t units;
  int n;
  int err;
  BOOL lossy;

  *result = NULL;
  if (utf8 == NULL)
    return 0;
  for (p = (const unsigned char*) utf8; *p != 0 && *p < 0x80; ++p) {}
  if (*p == 0) {
    *result = uv__strdup(utf8);
    return *result == NULL ? UV_ENOMEM : 0;
  }
  /* Win95 supports ANSI conversion but has no CP_UTF8 code page. */
  units = uv_wtf8_length_as_utf16(utf8);
  if (units < 0)
    return (int) units;
  if (units >= INT_MAX)
    return UV_E2BIG;
  wide = uv__malloc((size_t) units * sizeof(*wide));
  if (wide == NULL)
    return UV_ENOMEM;
  uv_wtf8_to_utf16(utf8, wide, units);
  ansi = NULL;
  roundtrip = NULL;
  n = WideCharToMultiByte(CP_ACP, 0, wide, (int) units, NULL, 0, NULL, NULL);
  if (n == 0) {
    err = uv_translate_sys_error(GetLastError());
    goto done;
  }
  ansi = uv__malloc(n);
  roundtrip = uv__malloc((size_t) units * sizeof(*roundtrip));
  if (ansi == NULL || roundtrip == NULL) {
    err = UV_ENOMEM;
    goto done;
  }
  lossy = FALSE;
  if (!WideCharToMultiByte(CP_ACP, 0, wide, (int) units, ansi, n, NULL, &lossy)) {
    err = uv_translate_sys_error(GetLastError());
    goto done;
  }
  /* A best-fit conversion can change a character without using the
   * default byte. Reject remapped paths and arguments as well. */
  if (lossy || MultiByteToWideChar(CP_ACP, 0, ansi, n, roundtrip,
                                  (int) units) != units ||
      memcmp(wide, roundtrip, (size_t) units * sizeof(*wide)) != 0) {
    err = UV_ECHARSET;
    goto done;
  }
  *result = ansi;
  ansi = NULL;
  err = 0;

done:
  uv__free(roundtrip);
  uv__free(ansi);
  uv__free(wide);
  return err;
}


/* Build a command line using the Windows CRT's quote and backslash rules. */
static int uv__win95_append_arg(char** line, size_t* size,
                                const char* arg, int verbatim) {
  char* ansi;
  char* dst;
  char* buffer;
  size_t len;
  size_t slashes;
  int err;

  err = uv__win95_ansi(arg, &ansi);
  if (err != 0)
    return err;
  len = strlen(ansi);
  if (*size > SIZE_MAX - 4 || len > (SIZE_MAX - *size - 4) / 2) {
    uv__free(ansi);
    return UV_E2BIG;
  }
  buffer = uv__realloc(*line, *size + 2 * len + 4);
  if (buffer == NULL) {
    uv__free(ansi);
    return UV_ENOMEM;
  }
  *line = buffer;
  dst = buffer + *size;
  if (*size != 0)
    *dst++ = ' ';
  if (verbatim) {
    memcpy(dst, ansi, len);
    dst += len;
  } else {
    *dst++ = '"';
    slashes = 0;
    for (arg = ansi; *arg != 0; ++arg) {
      if (*arg == '\\') {
        ++slashes;
        continue;
      }
      if (*arg == '"')
        slashes = 2 * slashes + 1;
      memset(dst, '\\', slashes);
      dst += slashes;
      slashes = 0;
      *dst++ = *arg;
    }
    memset(dst, '\\', 2 * slashes);
    dst += 2 * slashes;
    *dst++ = '"';
  }
  *dst = 0;
  *size = dst - buffer;
  uv__free(ansi);
  return 0;
}


static int uv__win95_environment(char** env, char** result) {
  char* ansi;
  char* block;
  size_t len;
  size_t used;
  int err;

  *result = NULL;
  if (env == NULL)
    return 0;
  used = 0;
  for (; *env != NULL; ++env) {
    err = uv__win95_ansi(*env, &ansi);
    if (err != 0)
      return err;
    len = strlen(ansi) + 1;
    if (len > SIZE_MAX - used - 1) {
      uv__free(ansi);
      return UV_E2BIG;
    }
    block = uv__realloc(*result, used + len + 1);
    if (block == NULL) {
      uv__free(ansi);
      return UV_ENOMEM;
    }
    *result = block;
    memcpy(block + used, ansi, len);
    used += len;
    block[used] = 0;
    uv__free(ansi);
  }
  if (*result == NULL) {
    *result = uv__calloc(2, 1);
    if (*result == NULL)
      return UV_ENOMEM;
  }
  return 0;
}


struct uv__win95_stdio {
  HANDLE child;
  HANDLE reader;
  HANDLE peer;
  uv_pipe_t* pipe;
  struct uv__win95_pipe_pair_s* pair;
  struct uv__win95_pipe_peer* writer;
};

static int uv__win95_spawn_lock(HANDLE* mutex) {
  static const char hex[] = "0123456789abcdef";
  char name[] = "libuv.win95.spawn.00000000";
  DWORD pid = GetCurrentProcessId();
  DWORD status;
  unsigned int i;

  /* Win95 inherits every flagged handle. Keep temporary inheritable
   * duplicates from leaking between simultaneous libuv spawns. */
  for (i = 0; i < 8; ++i) {
    name[sizeof(name) - 2 - i] = hex[pid & 15];
    pid >>= 4;
  }
  *mutex = CreateMutexA(NULL, FALSE, name);
  if (*mutex == NULL)
    return uv_translate_sys_error(GetLastError());
  status = WaitForSingleObject(*mutex, INFINITE);
  if (status != WAIT_OBJECT_0 && status != WAIT_ABANDONED) {
    int err = uv_translate_sys_error(GetLastError());
    CloseHandle(*mutex);
    *mutex = NULL;
    return err;
  }
  return 0;
}

void uv_disable_stdio_inheritance(void) {
  typedef BOOL (WINAPI *set_handle_information_fn)(HANDLE, DWORD, DWORD);
  static const DWORD stdio[] = {
    STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE
  };
  set_handle_information_fn set_info;
  STARTUPINFOA startup;
  unsigned int count;
  unsigned int i;
  unsigned char* handles;
  HANDLE handle;

  /* Win95 cannot change the flag in place. The legacy spawn path creates
   * its pipe endpoints non-inheritable and opts in on the child duplicates.
   * Still honor the normal best-effort operation on Windows hosts where the
   * later API is implemented. */
  set_info = (set_handle_information_fn)
      GetProcAddress(GetModuleHandleA("KERNEL32.DLL"), "SetHandleInformation");
  if (set_info == NULL)
    return;
  for (i = 0; i < ARRAY_SIZE(stdio); ++i) {
    handle = GetStdHandle(stdio[i]);
    if (handle != NULL && handle != INVALID_HANDLE_VALUE)
      set_info(handle, HANDLE_FLAG_INHERIT, 0);
  }

  memset(&startup, 0, sizeof(startup));
  startup.cb = sizeof(startup);
  GetStartupInfoA(&startup);
  if (startup.lpReserved2 == NULL || startup.cbReserved2 < sizeof(count))
    return;
  memcpy(&count, startup.lpReserved2, sizeof(count));
  if (count > 256 || sizeof(count) + count * (1 + sizeof(HANDLE)) >
                         startup.cbReserved2)
    return;
  /* Inherited CRT descriptors: count, one flag byte per entry, then the
   * corresponding native handles (possibly unaligned). */
  handles = startup.lpReserved2 + sizeof(count) + count;
  for (i = 0; i < count; ++i) {
    if (!(startup.lpReserved2[sizeof(count) + i] & 1))
      continue;
    memcpy(&handle, handles + i * sizeof(handle), sizeof(handle));
    if (handle != NULL && handle != INVALID_HANDLE_VALUE &&
        handle != (HANDLE) -2)
      set_info(handle, HANDLE_FLAG_INHERIT, 0);
  }
}


static int uv__win95_child_stdio(uv_loop_t* loop,
                                 const uv_stdio_container_t* entry,
                                 int index,
                                 struct uv__win95_stdio* stdio) {
  HANDLE source;
  HANDLE owned;
  uv_pipe_t* pipe;
  int err;

  owned = NULL;
  if (entry == NULL || entry->flags == UV_IGNORE) {
    owned = CreateFileA("NUL", index == 0 ? GENERIC_READ : GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                        OPEN_EXISTING, 0, NULL);
    if (owned == INVALID_HANDLE_VALUE)
      return uv_translate_sys_error(GetLastError());
    source = owned;
  } else if (entry->flags == UV_INHERIT_FD) {
    source = (HANDLE) _get_osfhandle(entry->data.fd);
    if (source == INVALID_HANDLE_VALUE || source == NULL || source == (HANDLE) -2)
      return UV_EBADF;
  } else if (entry->flags == UV_INHERIT_STREAM) {
    pipe = (uv_pipe_t*) entry->data.stream;
    if (pipe == NULL || pipe->loop != loop || pipe->type != UV_NAMED_PIPE ||
        uv__is_closing(pipe) || pipe->handle == INVALID_HANDLE_VALUE ||
        !(pipe->flags & (index == 0 ? UV_HANDLE_READABLE : UV_HANDLE_WRITABLE)))
      return UV_EINVAL;
    source = pipe->handle;
    if (index != 0 && pipe->win95_pair != NULL) {
      stdio->pair = pipe->win95_pair;
      stdio->writer = uv__malloc(sizeof(*stdio->writer));
      if (stdio->writer == NULL)
        return UV_ENOMEM;
    }
  } else if (entry->flags == (UV_CREATE_PIPE | UV_WRITABLE_PIPE)) {
    pipe = (uv_pipe_t*) entry->data.stream;
    if (pipe == NULL || pipe->loop != loop || pipe->type != UV_NAMED_PIPE ||
        pipe->ipc || uv__is_closing(pipe) ||
        pipe->handle != INVALID_HANDLE_VALUE)
      return UV_EINVAL;
    if (!CreatePipe(&stdio->reader, &owned, NULL, 0))
      return uv_translate_sys_error(GetLastError());
    stdio->pipe = pipe;
    source = owned;
  } else {
    return UV_ENOTSUP;
  }
  err = uv__win95_duplicate(source, &stdio->child, TRUE);
  uv__win95_close_handle(owned);
  return err;
}


int uv_spawn(uv_loop_t* loop,
             uv_process_t* process,
             const uv_process_options_t* options) {
  struct uv__win95_stdio stdio[3];
  STARTUPINFOA startup;
  PROCESS_INFORMATION child;
  HANDLE spawn_mutex;
  char* application;
  char* command;
  char* env;
  char* cwd;
  char executable[MAX_PATH];
  DWORD n;
  DWORD flags;
  size_t size;
  int i;
  int j;
  int err;

  uv__handle_init(loop, (uv_handle_t*) process, UV_PROCESS);
  process->process_handle = INVALID_HANDLE_VALUE;
  process->pid = 0;
  process->exit_signal = 0;
  process->exit_cb = options->exit_cb;
  if (options->file == NULL || *options->file == 0 || options->args == NULL ||
      options->args[0] == NULL || options->stdio_count < 0 ||
      (options->stdio_count > 0 && options->stdio == NULL))
    return UV_EINVAL;
  if (options->stdio_count > 3 || options->cpumask != NULL ||
      (options->flags & (UV_PROCESS_SETUID | UV_PROCESS_SETGID)))
    return UV_ENOTSUP;

  application = NULL;
  command = NULL;
  cwd = NULL;
  spawn_mutex = NULL;
  env = NULL;
  size = 0;
  memset(stdio, 0, sizeof(stdio));
  memset(&child, 0, sizeof(child));
  err = uv__win95_ansi(options->file, &application);
  if (err == 0)
    err = uv__win95_ansi(options->cwd, &cwd);
  if (err == 0)
    err = uv__win95_environment(options->env, &env);
  for (i = 0; err == 0 && options->args[i] != NULL; ++i)
    err = uv__win95_append_arg(&command, &size, options->args[i],
             options->flags & UV_PROCESS_WINDOWS_VERBATIM_ARGUMENTS);
  if (err != 0)
    goto done;

  /* SearchPath handles bare command names. Keep the executable path
   * independent of argv[0]. */
  if (strchr(application, '\\') == NULL && strchr(application, '/') == NULL &&
      strchr(application, ':') == NULL) {
    n = SearchPathA(NULL, application, ".exe", sizeof(executable),
                    executable, NULL);
    if (n == 0) {
      err = uv_translate_sys_error(GetLastError());
      goto done;
    }
    if (n >= sizeof(executable)) {
      err = UV_ENAMETOOLONG;
      goto done;
    }
  } else {
    if (strlen(application) >= sizeof(executable)) {
      err = UV_ENAMETOOLONG;
      goto done;
    }
    strcpy(executable, application);
  }
  /* Win95 CreateProcessA requires backslashes in lpApplicationName. */
  for (i = 0; executable[i] != '\0'; ++i)
    if (executable[i] == '/')
      executable[i] = '\\';

  err = uv__win95_spawn_lock(&spawn_mutex);
  if (err != 0)
    goto done;
  for (i = 0; i < 3; ++i) {
    err = uv__win95_child_stdio(loop,
                                i < options->stdio_count ? &options->stdio[i]
                                                         : NULL,
                                i, &stdio[i]);
    if (err != 0)
      goto done;
    if (stdio[i].pipe != NULL) {
      for (j = 0; j < i; ++j) {
        if (stdio[i].pipe == stdio[j].pipe) {
          err = UV_EBUSY;
          goto done;
        }
      }
    }
  }

  memset(&startup, 0, sizeof(startup));
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  if (options->flags & (UV_PROCESS_WINDOWS_HIDE |
                        UV_PROCESS_WINDOWS_HIDE_CONSOLE |
                        UV_PROCESS_WINDOWS_HIDE_GUI)) {
    startup.dwFlags |= STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
  }
  startup.hStdInput = stdio[0].child;
  startup.hStdOutput = stdio[1].child;
  startup.hStdError = stdio[2].child;
  flags = 0;
  if (options->flags & UV_PROCESS_DETACHED)
    flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
  if (!CreateProcessA(executable, command, NULL, NULL, TRUE, flags, env, cwd,
                      &startup, &child)) {
    err = uv_translate_sys_error(GetLastError());
    goto done;
  }

  /* Give each capture stream a process reference independent of uv_close on
   * the process handle, so its final data can still be drained. */
  for (i = 0; i < 3; ++i) {
    if (stdio[i].pipe == NULL && stdio[i].writer == NULL)
      continue;
    err = uv__win95_duplicate(child.hProcess, &stdio[i].peer, FALSE);
    if (err != 0) {
      TerminateProcess(child.hProcess, 1);
      goto done;
    }
  }

  process->pid = child.dwProcessId;
  process->process_handle = child.hProcess;
  child.hProcess = NULL;
  for (i = 0; i < 3; ++i) {
    if (stdio[i].pipe != NULL) {
      stdio[i].pipe->handle = stdio[i].reader;
      stdio[i].pipe->win95_peer = stdio[i].peer;
      stdio[i].pipe->flags |= UV_HANDLE_READABLE;
      stdio[i].reader = NULL;
      stdio[i].peer = NULL;
    } else if (stdio[i].writer != NULL) {
      stdio[i].writer->process = stdio[i].peer;
      stdio[i].writer->next = stdio[i].pair->peers;
      stdio[i].pair->peers = stdio[i].writer;
      stdio[i].writer = NULL;
      stdio[i].peer = NULL;
    }
  }
  uv__handle_start(process);

done:
  for (i = 0; i < 3; ++i) {
    uv__win95_close_handle(stdio[i].child);
    uv__win95_close_handle(stdio[i].reader);
    uv__win95_close_handle(stdio[i].peer);
    uv__free(stdio[i].writer);
  }
  if (spawn_mutex != NULL) {
    ReleaseMutex(spawn_mutex);
    CloseHandle(spawn_mutex);
  }
  uv__win95_close_handle(child.hThread);
  uv__win95_close_handle(child.hProcess);
  uv__free(cwd);
  uv__free(env);
  uv__free(command);
  uv__free(application);
  return err;
}


static int uv__win95_kill(HANDLE process, int signum) {
  DWORD status;

  status = WaitForSingleObject(process, 0);
  if (status == WAIT_OBJECT_0)
    return UV_ESRCH;
  if (status == WAIT_FAILED)
    return uv_translate_sys_error(GetLastError());
  if (signum == 0)
    return 0;
  if (signum != SIGTERM && signum != SIGINT && signum != SIGKILL)
    return UV_ENOSYS;
  if (!TerminateProcess(process, 1))
    return uv_translate_sys_error(GetLastError());
  return 0;
}


int uv_process_kill(uv_process_t* process, int signum) {
  int err;
  if (uv__is_closing(process) || process->process_handle == INVALID_HANDLE_VALUE)
    return UV_ESRCH;
  err = uv__win95_kill(process->process_handle, signum);
  if (err == 0 && signum != 0)
    process->exit_signal = signum;
  return err;
}


int uv_kill(int pid, int signum) {
  HANDLE process;
  DWORD access;
  DWORD err;
  int result;

  if (pid == 0)
    return uv__win95_kill(GetCurrentProcess(), signum);
  access = SYNCHRONIZE;
  if (signum != 0)
    access |= PROCESS_TERMINATE;
  process = OpenProcess(access, FALSE, (DWORD) pid);
  if (process == NULL) {
    err = GetLastError();
    return err == ERROR_INVALID_PARAMETER ? UV_ESRCH
                                          : uv_translate_sys_error(err);
  }
  result = uv__win95_kill(process, signum);
  CloseHandle(process);
  return result;
}
