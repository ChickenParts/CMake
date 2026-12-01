/* Distributed under the OSI-approved BSD 3-Clause License. See accompanying
   file LICENSE.rst or https://cmake.org/licensing for details. */
#pragma once

#include <windows.h>

namespace cmWin95Process {

using ReadOutput = void (*)(void*, bool, char*, DWORD);

struct Result
{
  DWORD Error = ERROR_SUCCESS;
  DWORD ExitCode = 0;
  bool TimedOut = false;
};

Result Run(char* command, char const* directory, char* environment,
           HANDLE input, HANDLE output, HANDLE error, bool merge,
           DWORD timeout, ReadOutput read, void* data);

}
