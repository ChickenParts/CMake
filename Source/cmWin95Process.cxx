/* Distributed under the OSI-approved BSD 3-Clause License. See accompanying
   file LICENSE.rst or https://cmake.org/licensing for details. */
#include "cmWin95Process.h"

namespace cmWin95Process {
namespace {

class Handle
{
public:
  Handle() = default;
  Handle(Handle const&) = delete;
  Handle& operator=(Handle const&) = delete;
  ~Handle() { this->Close(); }

  void Close()
  {
    if (this->Value && this->Value != INVALID_HANDLE_VALUE) {
      CloseHandle(this->Value);
    }
    this->Value = nullptr;
  }

  HANDLE Value = nullptr;
};

struct Pipe
{
  DWORD Open(HANDLE external, DWORD access)
  {
    Handle local;
    if (external == INVALID_HANDLE_VALUE) {
      if (!CreatePipe(&this->Reader.Value, &local.Value, nullptr, 0)) {
        return GetLastError();
      }
      external = local.Value;
    } else if (!external) {
      local.Value =
        CreateFileA("NUL", access, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                    OPEN_EXISTING, 0, nullptr);
      if (local.Value == INVALID_HANDLE_VALUE) {
        return GetLastError();
      }
      external = local.Value;
    }
    HANDLE self = GetCurrentProcess();
    if (!DuplicateHandle(self, external, self, &this->Child.Value, 0, TRUE,
                         DUPLICATE_SAME_ACCESS)) {
      return GetLastError();
    }
    return ERROR_SUCCESS;
  }

  DWORD Drain(bool exited, bool errorStream, ReadOutput read, void* data)
  {
    if (!this->Reader.Value) {
      return ERROR_SUCCESS;
    }
    DWORD available = 0;
    if (!PeekNamedPipe(this->Reader.Value, nullptr, 0, nullptr, &available,
                       nullptr)) {
      DWORD error = GetLastError();
      if (error != ERROR_BROKEN_PIPE) {
        return error;
      }
      this->Reader.Close();
      return ERROR_SUCCESS;
    }
    char buffer[4096];
    if (!exited && available > sizeof(buffer)) {
      available = sizeof(buffer);
    }
    while (available) {
      DWORD bytes = 0;
      DWORD wanted = available < sizeof(buffer) ? available : sizeof(buffer);
      if (!ReadFile(this->Reader.Value, buffer, wanted, &bytes, nullptr)) {
        DWORD error = GetLastError();
        if (error != ERROR_BROKEN_PIPE) {
          return error;
        }
        this->Reader.Close();
        break;
      }
      if (!bytes) {
        break;
      }
      if (read) {
        read(data, errorStream, buffer, bytes);
      }
      available -= bytes;
    }
    return ERROR_SUCCESS;
  }

  Handle Reader;
  Handle Child;
};

}

Result Run(char* command, char const* directory, char* environment,
           HANDLE input, HANDLE output, HANDLE error, bool merge,
           DWORD timeout, ReadOutput read, void* data)
{
  Result result;
  Pipe in;
  Pipe out;
  Pipe err;
  // An invalid output handle requests capture. An absent input uses NUL.
  result.Error =
    in.Open(input == INVALID_HANDLE_VALUE ? nullptr : input, GENERIC_READ);
  if (!result.Error) {
    result.Error = out.Open(output, GENERIC_WRITE);
  }
  if (!result.Error && !merge) {
    result.Error = err.Open(error, GENERIC_WRITE);
  }
  if (result.Error) {
    return result;
  }

  STARTUPINFOA startup = {};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  startup.wShowWindow = SW_HIDE;
  startup.hStdInput = in.Child.Value;
  startup.hStdOutput = out.Child.Value;
  startup.hStdError = merge ? out.Child.Value : err.Child.Value;
  PROCESS_INFORMATION info = {};
  if (!CreateProcessA(nullptr, command, nullptr, nullptr, TRUE, 0, environment,
                      directory, &startup, &info)) {
    result.Error = GetLastError();
    return result;
  }

  in.Child.Close();
  out.Child.Close();
  err.Child.Close();
  CloseHandle(info.hThread);
  Handle child;
  child.Value = info.hProcess;
  DWORD start = GetTickCount();
  bool capture = out.Reader.Value || err.Reader.Value;
  for (;;) {
    DWORD status = WaitForSingleObject(child.Value, 0);
    if (status == WAIT_FAILED) {
      result.Error = GetLastError();
      break;
    }
    bool exited = status == WAIT_OBJECT_0;
    result.Error = out.Drain(exited, false, read, data);
    if (!result.Error) {
      result.Error = err.Drain(exited, true, read, data);
    }
    if (result.Error) {
      break;
    }
    if (exited) {
      if (!GetExitCodeProcess(child.Value, &result.ExitCode)) {
        result.Error = GetLastError();
      }
      return result;
    }
    DWORD wait = INFINITE;
    if (timeout != INFINITE) {
      DWORD elapsed = GetTickCount() - start;
      if (elapsed >= timeout) {
        result.TimedOut = true;
        break;
      }
      wait = timeout - elapsed;
    }
    if (capture && wait > 10) {
      wait = 10;
    }
    if (WaitForSingleObject(child.Value, wait) == WAIT_FAILED) {
      result.Error = GetLastError();
      break;
    }
  }
  // Closing the read ends releases a child blocked in a pipe write.
  out.Reader.Close();
  err.Reader.Close();
  if (TerminateProcess(child.Value, 1)) {
    WaitForSingleObject(child.Value, INFINITE);
  }
  return result;
}

}
