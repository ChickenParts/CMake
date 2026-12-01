/* Win95 utility functions. Distributed under the libuv license, see LICENSE. */
#include "uv.h"
#include "internal.h"

#include <tlhelp32.h>

uv_pid_t uv_os_getpid(void) {
  return GetCurrentProcessId();
}


uv_pid_t uv_os_getppid(void) {
  PROCESSENTRY32 entry;
  HANDLE snapshot;
  DWORD pid;
  uv_pid_t parent;
  BOOL found;

  snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE)
    return -1;
  pid = GetCurrentProcessId();
  parent = -1;
  entry.dwSize = sizeof(entry);
  for (found = Process32First(snapshot, &entry); found;
       found = Process32Next(snapshot, &entry)) {
    if (entry.th32ProcessID == pid) {
      parent = entry.th32ParentProcessID;
      break;
    }
  }
  CloseHandle(snapshot);
  return parent;
}


uint64_t uv_hrtime(void) {
  LARGE_INTEGER frequency;
  LARGE_INTEGER counter;

  if (!QueryPerformanceFrequency(&frequency) ||
      !QueryPerformanceCounter(&counter))
    uv_fatal_error(GetLastError(), "QueryPerformanceCounter");
  return (uint64_t) ((double) counter.QuadPart * 1000000000.0 /
                     (double) frequency.QuadPart);
}


int uv_gettimeofday(uv_timeval64_t* tv) {
  const int64_t epoch = 116444736000000000LL;
  FILETIME file_time;
  ULARGE_INTEGER ticks;
  int64_t unix_ticks;
  int64_t remainder;

  if (tv == NULL)
    return UV_EINVAL;
  GetSystemTimeAsFileTime(&file_time);
  ticks.LowPart = file_time.dwLowDateTime;
  ticks.HighPart = file_time.dwHighDateTime;
  unix_ticks = (int64_t) ticks.QuadPart - epoch;
  tv->tv_sec = unix_ticks / 10000000;
  remainder = unix_ticks % 10000000;
  if (remainder < 0) {
    --tv->tv_sec;
    remainder += 10000000;
  }
  tv->tv_usec = (int32_t) (remainder / 10);
  return 0;
}
