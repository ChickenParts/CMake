/* Distributed under the OSI-approved BSD 3-Clause License.  See accompanying
   file Copyright.txt or https://cmake.org/licensing#kwsys for details.  */
#ifdef __osf__
#  define _OSF_SOURCE
#  define _POSIX_C_SOURCE 199506L
#  define _XOPEN_SOURCE_EXTENDED
#endif

#include "kwsysPrivate.h"
#include KWSYS_HEADER(Encoding.hxx)
#include KWSYS_HEADER(Encoding.h)
#include KWSYS_HEADER(String.h)

// Work-around CMake dependency scanning limitation.  This must
// duplicate the above list of headers.
#if 0
#  include "Encoding.h.in"
#  include "Encoding.hxx.in"
#  include "String.h"
#endif

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifdef _MSC_VER
#  pragma warning(disable : 4786)
#endif

// Windows API.
#if defined(_WIN32)
#  include <windows.h>
#endif

#if defined(_WIN32) && !defined(CMAKE_WIN95)
namespace {
// Split a command line into arguments using the same rules as
// CommandLineToArgvW, which is in shell32.dll.  Loading shell32.dll
// also loads user32.dll, gdi32.dll and others, and costs several
// milliseconds at the start of every process that uses this class.
std::vector<std::wstring> SplitCommandLine(wchar_t const* p)
{
  std::vector<std::wstring> args;
  if (!*p) {
    // An empty command line gives the path of the executable.
    std::wstring path(MAX_PATH, L'\0');
    DWORD n;
    while ((n = GetModuleFileNameW(nullptr, &path[0],
                                   static_cast<DWORD>(path.size()))) ==
           path.size()) {
      path.resize(path.size() * 2);
    }
    path.resize(n);
    args.emplace_back(std::move(path));
    return args;
  }
  // The program name is taken as is, up to the closing quote if it
  // starts with one, or else up to the first space or tab.
  std::wstring arg;
  if (*p == L'"') {
    for (++p; *p && *p != L'"'; ++p) {
      arg += *p;
    }
    if (*p == L'"') {
      ++p;
    }
  } else {
    for (; *p && *p != L' ' && *p != L'\t'; ++p) {
      arg += *p;
    }
  }
  args.emplace_back(std::move(arg));
  for (;;) {
    while (*p == L' ' || *p == L'\t') {
      ++p;
    }
    if (!*p) {
      break;
    }
    arg.clear();
    bool quoted = false;
    for (;;) {
      size_t backslashes = 0;
      while (*p == L'\\') {
        ++backslashes;
        ++p;
      }
      if (*p == L'"') {
        arg.append(backslashes / 2, L'\\');
        if (backslashes % 2) {
          arg += L'"';
          ++p;
        } else if (quoted && p[1] == L'"') {
          // A doubled quote inside quotes is a literal quote, and ends
          // the quoted part.
          arg += L'"';
          p += 2;
          quoted = false;
        } else {
          quoted = !quoted;
          ++p;
        }
        continue;
      }
      arg.append(backslashes, L'\\');
      if (!*p || (!quoted && (*p == L' ' || *p == L'\t'))) {
        break;
      }
      arg += *p++;
    }
    args.emplace_back(std::move(arg));
  }
  return args;
}
}
#endif

#if defined(_WIN32) && defined(CMAKE_WIN95)
// Win95 NLS does not implement CP_UTF8. Decode strictly into UTF-16, then
// use CP_ACP with a checked round trip to reject default/best-fit mappings.
static bool Win95Utf8Decode(std::string const& input, std::wstring& out)
{
  for (size_t i = 0; i < input.size();) {
    unsigned char c = static_cast<unsigned char>(input[i++]);
    unsigned int cp;
    unsigned int n;
    unsigned int min;
    if (c < 0x80) {
      cp = c;
      n = 0;
      min = 0;
    } else if (c >= 0xc2 && c <= 0xdf) {
      cp = c & 31;
      n = 1;
      min = 0x80;
    } else if (c >= 0xe0 && c <= 0xef) {
      cp = c & 15;
      n = 2;
      min = 0x800;
    } else if (c >= 0xf0 && c <= 0xf4) {
      cp = c & 7;
      n = 3;
      min = 0x10000;
    } else {
      return false;
    }
    if (input.size() - i < n) {
      return false;
    }
    while (n--) {
      unsigned char t = static_cast<unsigned char>(input[i++]);
      if ((t & 0xc0) != 0x80) {
        return false;
      }
      cp = (cp << 6) | (t & 63);
    }
    if (!cp || cp < min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) {
      return false;
    }
    if (cp < 0x10000) {
      out.push_back(static_cast<wchar_t>(cp));
    } else {
      cp -= 0x10000;
      out.push_back(static_cast<wchar_t>(0xd800 + (cp >> 10)));
      out.push_back(static_cast<wchar_t>(0xdc00 + (cp & 1023)));
    }
  }
  return true;
}
static bool Win95Utf8Encode(std::wstring const& wide, std::string& out)
{
  for (size_t i = 0; i < wide.size(); ++i) {
    unsigned int cp = static_cast<unsigned short>(wide[i]);
    if (cp >= 0xd800 && cp <= 0xdbff) {
      if (++i == wide.size()) {
        return false;
      }
      unsigned int low = static_cast<unsigned short>(wide[i]);
      if (low < 0xdc00 || low > 0xdfff) {
        return false;
      }
      cp = 0x10000 + ((cp - 0xd800) << 10) + low - 0xdc00;
    } else if (cp >= 0xdc00 && cp <= 0xdfff) {
      return false;
    }
    if (cp < 0x80) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      out.push_back(static_cast<char>(0xc0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 63)));
    } else if (cp < 0x10000) {
      out.push_back(static_cast<char>(0xe0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 63)));
      out.push_back(static_cast<char>(0x80 | (cp & 63)));
    } else {
      out.push_back(static_cast<char>(0xf0 | (cp >> 18)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 63)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 63)));
      out.push_back(static_cast<char>(0x80 | (cp & 63)));
    }
  }
  return true;
}
static bool Win95AcpDecode(std::string const& s, std::wstring& w)
{
  int n = MultiByteToWideChar(CP_ACP, 0, s.data(), static_cast<int>(s.size()),
                              nullptr, 0);
  if (!n) {
    return false;
  }
  w.resize(n);
  return MultiByteToWideChar(CP_ACP, 0, s.data(), static_cast<int>(s.size()),
                             &w[0], n) == n;
}
static bool Win95AcpEncode(std::wstring const& w, std::string& s)
{
  BOOL used = FALSE;
  int n = WideCharToMultiByte(CP_ACP, 0, w.data(), static_cast<int>(w.size()),
                              nullptr, 0, nullptr, &used);
  if (!n || used) {
    return false;
  }
  s.resize(n);
  used = FALSE;
  return WideCharToMultiByte(CP_ACP, 0, w.data(), static_cast<int>(w.size()),
                             &s[0], n, nullptr, &used) == n &&
    !used;
}
static bool Win95Convert(std::string const& input, bool toAnsi,
                         std::string& output)
{
  output.clear();
  if (input.empty()) {
    return true;
  }
  if (input.size() > INT_MAX || input.find('\0') != std::string::npos) {
    errno = EINVAL;
    return false;
  }
  std::wstring wide, check;
  std::string result, original;
  bool ok =
    toAnsi ? Win95Utf8Decode(input, wide) : Win95AcpDecode(input, wide);
  if (ok) {
    ok = toAnsi ? Win95AcpEncode(wide, result) : Win95Utf8Encode(wide, result);
  }
  if (ok) {
    ok =
      toAnsi ? Win95AcpDecode(result, check) : Win95Utf8Decode(result, check);
  }
  if (ok) {
    ok = toAnsi ? Win95Utf8Encode(wide, original)
                : Win95AcpEncode(wide, original);
  }
  if (!ok || check != wide || original != input) {
    errno = EINVAL;
    return false;
  }
  output.swap(result);
  return true;
}
#endif

namespace KWSYS_NAMESPACE {

#if defined(_WIN32) && defined(CMAKE_WIN95)
bool Encoding::Win95ToAnsi(std::string const& s, std::string& out)
{
  return Win95Convert(s, true, out);
}
bool Encoding::Win95ToUtf8(std::string const& s, std::string& out)
{
  return Win95Convert(s, false, out);
}

bool Encoding::Win95ToUtf8(std::wstring const& s, std::string& out)
{
  std::string result;
  if (!Win95Utf8Encode(s, result)) {
    return false;
  }
  out.swap(result);
  return true;
}

bool Encoding::Win95Utf8ToWide(std::string const& s, std::wstring& out)
{
  std::wstring wide;
  if (!Win95Utf8Decode(s, wide)) {
    return false;
  }
  out.swap(wide);
  return true;
}
#endif

Encoding::CommandLineArguments Encoding::CommandLineArguments::Main(
  int argc, char const* const* argv)
{
#if defined(_WIN32) && defined(CMAKE_WIN95)
  std::vector<std::string> utf8(argc);
  std::vector<char const*> args(argc);
  for (int i = 0; i < argc; ++i) {
    if (!argv[i] || !Encoding::Win95ToUtf8(argv[i], utf8[i])) {
      std::abort();
    }
    args[i] = utf8[i].c_str();
  }
  return CommandLineArguments(argc, args.data());
#elif defined(_WIN32)
  (void)argc;
  (void)argv;

  std::vector<std::wstring> w_av = SplitCommandLine(GetCommandLineW());
  int ac = static_cast<int>(w_av.size());

  std::vector<std::string> av1(ac);
  std::vector<char const*> av2(ac);
  for (int i = 0; i < ac; i++) {
    av1[i] = ToNarrow(w_av[i]);
    av2[i] = av1[i].c_str();
  }
  return CommandLineArguments(ac, &av2[0]);
#else
  return CommandLineArguments(argc, argv);
#endif
}

Encoding::CommandLineArguments::CommandLineArguments(int ac,
                                                     char const* const* av)
{
  this->argv_.resize(ac + 1);
  for (int i = 0; i < ac; i++) {
    this->argv_[i] = strdup(av[i]);
  }
  this->argv_[ac] = nullptr;
}

Encoding::CommandLineArguments::CommandLineArguments(int ac,
                                                     wchar_t const* const* av)
{
  this->argv_.resize(ac + 1);
  for (int i = 0; i < ac; i++) {
    this->argv_[i] = kwsysEncoding_DupToNarrow(av[i]);
  }
  this->argv_[ac] = nullptr;
}

Encoding::CommandLineArguments::~CommandLineArguments()
{
  for (size_t i = 0; i < this->argv_.size(); i++) {
    free(argv_[i]);
  }
}

Encoding::CommandLineArguments::CommandLineArguments(
  CommandLineArguments const& other)
{
  this->argv_.resize(other.argv_.size());
  for (size_t i = 0; i < this->argv_.size(); i++) {
    this->argv_[i] = other.argv_[i] ? strdup(other.argv_[i]) : nullptr;
  }
}

Encoding::CommandLineArguments& Encoding::CommandLineArguments::operator=(
  CommandLineArguments const& other)
{
  if (this != &other) {
    size_t i;
    for (i = 0; i < this->argv_.size(); i++) {
      free(this->argv_[i]);
    }

    this->argv_.resize(other.argv_.size());
    for (i = 0; i < this->argv_.size(); i++) {
      this->argv_[i] = other.argv_[i] ? strdup(other.argv_[i]) : nullptr;
    }
  }

  return *this;
}

int Encoding::CommandLineArguments::argc() const
{
  return static_cast<int>(this->argv_.size() - 1);
}

char const* const* Encoding::CommandLineArguments::argv() const
{
  return &this->argv_[0];
}

std::wstring Encoding::ToWide(std::string const& str)
{
  std::wstring wstr;
#if defined(_WIN32)
  int const wlength =
    MultiByteToWideChar(KWSYS_ENCODING_DEFAULT_CODEPAGE, 0, str.data(),
                        int(str.size()), nullptr, 0);
  if (wlength > 0) {
    wstr.resize(wlength);
    int r = MultiByteToWideChar(KWSYS_ENCODING_DEFAULT_CODEPAGE, 0, str.data(),
                                int(str.size()), &wstr[0], wlength);
    wstr.resize(static_cast<size_t>((std::max)(0, r)));
  }
#else
  size_t pos = 0;
  size_t nullPos = 0;
  do {
    if (pos < str.size() && str.at(pos) != '\0') {
      wstr += ToWide(str.c_str() + pos);
    }
    nullPos = str.find('\0', pos);
    if (nullPos != std::string::npos) {
      pos = nullPos + 1;
      wstr += wchar_t('\0');
    }
  } while (nullPos != std::string::npos);
#endif
  return wstr;
}

std::string Encoding::ToNarrow(std::wstring const& str)
{
  std::string nstr;
#if defined(_WIN32)
  int length =
    WideCharToMultiByte(KWSYS_ENCODING_DEFAULT_CODEPAGE, 0, str.c_str(),
                        int(str.size()), nullptr, 0, nullptr, nullptr);
  if (length > 0) {
    nstr.resize(length);
    int r =
      WideCharToMultiByte(KWSYS_ENCODING_DEFAULT_CODEPAGE, 0, str.c_str(),
                          int(str.size()), &nstr[0], length, nullptr, nullptr);
    nstr.resize(static_cast<size_t>((std::max)(0, r)));
  }
#else
  size_t pos = 0;
  size_t nullPos = 0;
  do {
    if (pos < str.size() && str.at(pos) != '\0') {
      nstr += ToNarrow(str.c_str() + pos);
    }
    nullPos = str.find(wchar_t('\0'), pos);
    if (nullPos != std::string::npos) {
      pos = nullPos + 1;
      nstr += '\0';
    }
  } while (nullPos != std::string::npos);
#endif
  return nstr;
}

std::wstring Encoding::ToWide(char const* cstr)
{
  std::wstring wstr;
  size_t length = kwsysEncoding_mbstowcs(nullptr, cstr, 0);
  if (length == 0 || length == static_cast<size_t>(-1)) {
    return wstr;
  }
  ++length;
  wstr.resize(length);
  length = kwsysEncoding_mbstowcs(&wstr[0], cstr, length);
  wstr.resize(length);
  return wstr;
}

std::string Encoding::ToNarrow(wchar_t const* wcstr)
{
  std::string str;
  size_t length = kwsysEncoding_wcstombs(nullptr, wcstr, 0);
  if (length == 0 || length == static_cast<size_t>(-1)) {
    return str;
  }
  ++length;
  str.resize(length);
  length = kwsysEncoding_wcstombs(&str[0], wcstr, length);
  str.resize(length);
  return str;
}

#if defined(_WIN32)
// Convert local paths to UNC style paths:
// * https://web.archive.org/web/20250329050419/
//   https://cpp.arsenmk.com/2015/12/handling-long-paths-on-windows.html

namespace {
// UNC prefix for local paths.
std::wstring const unc_local_prefix = L"\\\\?\\";

// UNC prefix for remote paths.
std::wstring const unc_remote_prefix = L"\\\\?\\UNC\\";

// The longest UNC prefix replaces two leading backslashes.
size_t const unc_max_space = unc_remote_prefix.length() - 2;
}

std::wstring Encoding::ToWindowsExtendedPath(std::string const& source)
{
  return ToWindowsExtendedPath(ToWide(source));
}

std::wstring Encoding::ToWindowsExtendedPath(char const* source)
{
  return ToWindowsExtendedPath(ToWide(source));
}

std::wstring Encoding::ToWindowsExtendedPath(std::wstring const& wsource)
{
  // Resolve any relative paths
  std::wstring wfull;
  DWORD wfull_len;

  // Try with a stack-allocated buffer first.
  wchar_t local_buf[512];
  size_t const local_buf_len = sizeof(local_buf) / sizeof(local_buf[0]);
  wfull_len =
    GetFullPathNameW(wsource.c_str(), local_buf_len, local_buf, nullptr);
  if (wfull_len <= local_buf_len) {
    // The stack-allocated buffer was large enough.  It holds the result.

    // Reserve room for the prefix added below.
    wfull.reserve(wfull_len + unc_max_space);

    // Store the absolute path to be returned.
    wfull.assign(local_buf, wfull_len);
  } else {
    // The stack-allocated buffer was too small, but now we know how
    // much to allocate on the heap.

    // Some versions of GetFullPathNameW return a slightly too-small size.
    wfull_len += 3;

    // Reserve room for the prefix added below.
    wfull.reserve(wfull_len + unc_max_space);

    // Try again with a heap-allocated buffer.
    wfull.resize(wfull_len, L'\0');
    wfull_len =
      GetFullPathNameW(wsource.c_str(), wfull_len, &wfull[0], nullptr);
    wfull.resize(wfull_len);
  }

  if (wfull_len >= 2 && kwsysString_isalpha(wfull[0]) &&
      wfull[1] == L':') { /* C:\Foo\bar\FooBar.txt */
    wfull.insert(0, unc_local_prefix);
    return wfull;
  } else if (wfull_len >= 2 && wfull[0] == L'\\' &&
             wfull[1] == L'\\') { /* Starts with \\ */
    if (wfull_len >= 4 && wfull[2] == L'?' &&
        wfull[3] == L'\\') { /* Starts with \\?\ */
      if (wfull_len >= 8 && wfull[4] == L'U' && wfull[5] == L'N' &&
          wfull[6] == L'C' &&
          wfull[7] == L'\\') { /* \\?\UNC\Foo\bar\FooBar.txt */
        return wfull;
      } else if (wfull_len >= 6 && kwsysString_isalpha(wfull[4]) &&
                 wfull[5] == L':') { /* \\?\C:\Foo\bar\FooBar.txt */
        return wfull;
      } else if (wfull_len >= 5) { /* \\?\Foo\bar\FooBar.txt */
        wfull.replace(0, 4, unc_remote_prefix);
        return wfull;
      }
    } else if (wfull_len >= 4 && wfull[2] == L'.' &&
               wfull[3] == L'\\') { /* Starts with \\.\ a device name */
      if (wfull_len >= 6 && kwsysString_isalpha(wfull[4]) &&
          wfull[5] == L':') { /* \\.\C:\Foo\bar\FooBar.txt */
        wfull.replace(0, 4, unc_local_prefix);
        return wfull;
      } else if (wfull_len >=
                 5) { /* \\.\Foo\bar\ Device name is left unchanged */
        return wfull;
      }
    } else if (wfull_len >= 3) { /* \\Foo\bar\FooBar.txt */
      wfull.replace(0, 2, unc_remote_prefix);
      return wfull;
    }
  }

  // If this case has been reached, then the path is invalid.  Leave it
  // unchanged
  return wsource;
}
#endif

} // namespace KWSYS_NAMESPACE
