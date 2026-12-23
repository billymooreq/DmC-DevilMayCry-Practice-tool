#include "update_net.h"

#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <cstdio>
#include <vector>

#include "json.hpp"
#include "version.h"

namespace updnet {

const Source kGitHub = {"https://api.github.com/repos/billymooreq/DmC-DevilMayCry-Practice-tool/releases/latest",
                        "https://github.com/billymooreq/DmC-DevilMayCry-Practice-tool/releases/download/", true};

namespace {

// winhttp.dll is loaded from System32 on the first request, not imported: the game's start does not pay for it, and a
// mod loader called winhttp.dll in the game folder is not picked up by accident.
struct Api {
#define F(name) decltype(&::name) name = nullptr
  F(WinHttpOpen);
  F(WinHttpSetTimeouts);
  F(WinHttpSetOption);
  F(WinHttpQueryOption);
  F(WinHttpCrackUrl);
  F(WinHttpConnect);
  F(WinHttpOpenRequest);
  F(WinHttpSendRequest);
  F(WinHttpReceiveResponse);
  F(WinHttpQueryHeaders);
  F(WinHttpReadData);
  F(WinHttpCloseHandle);
#undef F
  bool ok = false;
};

const Api& Http() {
  static const Api api = [] {
    Api a;
    wchar_t sys[MAX_PATH];
    UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    if (!n || n > MAX_PATH - 20) return a;
    HMODULE m = LoadLibraryW((std::wstring(sys) + L"\\winhttp.dll").c_str());
    if (!m) return a;
    a.ok = true;
#define F(name) a.ok &= (a.name = (decltype(a.name))GetProcAddress(m, #name)) != nullptr
    F(WinHttpOpen);
    F(WinHttpSetTimeouts);
    F(WinHttpSetOption);
    F(WinHttpQueryOption);
    F(WinHttpCrackUrl);
    F(WinHttpConnect);
    F(WinHttpOpenRequest);
    F(WinHttpSendRequest);
    F(WinHttpReceiveResponse);
    F(WinHttpQueryHeaders);
    F(WinHttpReadData);
    F(WinHttpCloseHandle);
#undef F
    return a;
  }();
  return api;
}

struct Handle {
  HINTERNET h = nullptr;
  ~Handle() {
    if (h) Http().WinHttpCloseHandle(h);
  }
};

struct Url {
  bool https = false;
  std::wstring host, path;
  INTERNET_PORT port = 0;
};

bool Crack(const std::wstring& u, Url* out) {
  URL_COMPONENTS c{sizeof c};
  c.dwSchemeLength = c.dwHostNameLength = c.dwUrlPathLength = c.dwExtraInfoLength = c.dwUserNameLength = (DWORD)-1;
  if (!Http().WinHttpCrackUrl(u.c_str(), 0, 0, &c) || c.dwUserNameLength) return false;
  out->https = c.nScheme == INTERNET_SCHEME_HTTPS;
  out->host.assign(c.lpszHostName, c.dwHostNameLength);
  out->path.assign(c.lpszUrlPath, c.dwUrlPathLength + c.dwExtraInfoLength);
  out->port = c.nPort;
  return true;
}

bool HostAllowed(const Source& src, const Url& u) {
  if (!src.githubOnly) return true;
  auto ends = [&](const wchar_t* tail) {
    size_t n = wcslen(tail);
    return u.host.size() >= n && _wcsicmp(u.host.c_str() + u.host.size() - n, tail) == 0;
  };
  return u.https && (_wcsicmp(u.host.c_str(), L"github.com") == 0 || _wcsicmp(u.host.c_str(), L"api.github.com") == 0 ||
                     ends(L".githubusercontent.com"));
}

bool Fail(std::string* err, const char* what, DWORD code) {
  if (err) *err = std::string(what) + " (" + std::to_string(code) + ")";
  return false;
}

bool Hex64(const std::string& s) {
  return s.size() == 64 && s.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
}

std::string Up(std::string s) {
  for (char& c : s) c = (char)toupper((unsigned char)c);
  return s;
}

std::wstring Beside(const std::wstring& target, const wchar_t* ext) {
  size_t dot = target.find_last_of(L'.'), slash = target.find_last_of(L'\\');
  return (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash) ? target.substr(0, dot) : target) + ext;
}

bool ReadAll(const std::wstring& path, std::string* out) {
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;
  DWORD size = GetFileSize(f, nullptr), got = 0;
  bool ok = size != INVALID_FILE_SIZE;
  if (ok) {
    out->resize(size);
    ok = !size || (ReadFile(f, &(*out)[0], size, &got, nullptr) && got == size);
  }
  CloseHandle(f);
  return ok;
}

}  // namespace

bool Fetch(const Source& src, const std::string& url, size_t maxBytes, int timeoutMs, std::string* body,
           std::string* err, std::atomic<int>* percent) {
  const Api& w = Http();
  if (!w.ok) return Fail(err, "winhttp.dll is not available", GetLastError());
  Url u;
  if (!Crack(std::wstring(url.begin(), url.end()), &u)) return Fail(err, "bad address", GetLastError());
  if (!HostAllowed(src, u)) return Fail(err, "address not allowed", 0);

  Handle ses, con, req;
  std::string agent = std::string("DmCPracticeTool/") + kToolVersion;
  std::wstring wagent(agent.begin(), agent.end());
  ses.h = w.WinHttpOpen(wagent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);  // Windows 8.1+
  if (!ses.h) ses.h = w.WinHttpOpen(wagent.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
  if (!ses.h) return Fail(err, "WinHttpOpen", GetLastError());
  w.WinHttpSetTimeouts(ses.h, timeoutMs, timeoutMs, timeoutMs, timeoutMs);
  // Windows 7 / 8 do not offer TLS 1.2 by themselves, GitHub takes nothing older. 1.3: only where it is known.
  DWORD tls = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | 0x2000 /* TLS1_3 */;
  if (!w.WinHttpSetOption(ses.h, WINHTTP_OPTION_SECURE_PROTOCOLS, &tls, sizeof tls)) {
    tls = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
    w.WinHttpSetOption(ses.h, WINHTTP_OPTION_SECURE_PROTOCOLS, &tls, sizeof tls);
  }
  con.h = w.WinHttpConnect(ses.h, u.host.c_str(), u.port, 0);
  if (!con.h) return Fail(err, "WinHttpConnect", GetLastError());
  req.h = w.WinHttpOpenRequest(con.h, L"GET", u.path.c_str(), nullptr, nullptr, nullptr,
                               u.https ? WINHTTP_FLAG_SECURE : 0);
  if (!req.h) return Fail(err, "WinHttpOpenRequest", GetLastError());
  if (!w.WinHttpSendRequest(req.h, nullptr, 0, nullptr, 0, 0, 0)) return Fail(err, "no connection", GetLastError());
  if (!w.WinHttpReceiveResponse(req.h, nullptr)) return Fail(err, "no answer", GetLastError());

  DWORD status = 0, n = sizeof status;
  w.WinHttpQueryHeaders(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &n, nullptr);
  if (status != 200) return Fail(err, "the server said", status);
  {  // where the redirects ended
    std::vector<wchar_t> f(8192);
    DWORD bytes = (DWORD)(f.size() * sizeof(wchar_t));
    Url fin;
    if (!w.WinHttpQueryOption(req.h, WINHTTP_OPTION_URL, f.data(), &bytes)) return Fail(err, "final address", GetLastError());
    f.back() = 0;
    if (!Crack(f.data(), &fin) || !HostAllowed(src, fin)) return Fail(err, "sent to an address that is not allowed", 0);
  }
  DWORD total = 0;
  n = sizeof total;
  if (!w.WinHttpQueryHeaders(req.h, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &total, &n, nullptr))
    total = 0;
  if (total > maxBytes) return Fail(err, "the file is too big", total);
  body->clear();
  if (percent) *percent = 0;
  std::vector<char> buf(64 * 1024);
  for (;;) {
    DWORD got = 0;
    if (!w.WinHttpReadData(req.h, buf.data(), (DWORD)buf.size(), &got)) return Fail(err, "the download stopped", GetLastError());
    if (!got) break;
    if (body->size() + got > maxBytes) return Fail(err, "the file is too big", (DWORD)body->size());
    body->append(buf.data(), got);
    if (percent && total) *percent = (int)std::min<unsigned long long>(100, body->size() * 100ull / total);
  }
  if (total && body->size() != total) return Fail(err, "the download is not complete", (DWORD)body->size());
  return true;
}

bool ParseRelease(const Source& src, const std::string& text, Release* out, std::string* err) {
  try {
    nlohmann::json j = nlohmann::json::parse(text);
    Release r;
    r.version = j.at("tag_name").get<std::string>();
    if (!r.version.empty() && (r.version[0] == 'v' || r.version[0] == 'V')) r.version.erase(0, 1);
    if (r.version.empty() || r.version.size() > 20 || r.version.find_first_not_of("0123456789.") != std::string::npos) {
      *err = "the tag is not a version number";
      return false;
    }
    for (const auto& a : j.at("assets")) {
      std::string name = a.value("name", ""), url = a.value("browser_download_url", "");
      if (url.compare(0, src.downloads.size(), src.downloads) != 0) continue;  // this repository only
      if (name == "dinput8.dll") {
        r.dllUrl = url;
        std::string d = a.contains("digest") && a["digest"].is_string() ? a["digest"].get<std::string>() : "";
        if (d.compare(0, 7, "sha256:") == 0 && Hex64(d.substr(7))) r.digest = Up(d.substr(7));
      } else if (name == "dinput8.dll.sha256") {
        r.shaUrl = url;
      }
    }
    *out = r;
    return true;
  } catch (const std::exception& e) {
    *err = e.what();
    return false;
  }
}

std::string HashFromShaFile(const std::string& text) {
  size_t i = 0;
  while (i < text.size()) {
    size_t e = i;
    while (e < text.size() && isxdigit((unsigned char)text[e])) ++e;
    if (e - i == 64) return Up(text.substr(i, 64));
    i = e + 1;
  }
  return "";
}

std::string Sha256(const std::string& data) {
  BCRYPT_ALG_HANDLE alg = nullptr;
  BCRYPT_HASH_HANDLE h = nullptr;
  UCHAR d[32] = {};
  bool ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
            BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) >= 0 &&
            BCryptHashData(h, (PUCHAR)data.data(), (ULONG)data.size(), 0) >= 0 && BCryptFinishHash(h, d, sizeof d, 0) >= 0;
  if (h) BCryptDestroyHash(h);
  if (alg) BCryptCloseAlgorithmProvider(alg, 0);
  if (!ok) return "";
  std::string s;
  char b[3];
  for (UCHAR c : d) snprintf(b, sizeof b, "%02X", c), s += b;
  return s;
}

int CompareVersions(const std::string& a, const std::string& b) {
  auto parts = [](const std::string& s) {
    std::vector<int> v;
    size_t i = !s.empty() && (s[0] == 'v' || s[0] == 'V') ? 1 : 0;
    while (i < s.size() && isdigit((unsigned char)s[i])) {
      int n = 0;
      for (; i < s.size() && isdigit((unsigned char)s[i]); ++i) n = std::min(1000000, n * 10 + (s[i] - '0'));
      v.push_back(n);
      if (i < s.size() && s[i] == '.') ++i;
      else break;
    }
    v.resize(4);
    return v;
  };
  std::vector<int> x = parts(a), y = parts(b);
  for (size_t i = 0; i < 4; ++i)
    if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
  return 0;
}

Install Swap(const std::wstring& path, const std::string& data, std::string* err) {
  std::wstring target = path;  // the name as it is on the disk: the game loads the DLL as "DINPUT8.dll"
  WIN32_FIND_DATAW fd;
  HANDLE ff = FindFirstFileW(path.c_str(), &fd);
  if (ff != INVALID_HANDLE_VALUE) {
    FindClose(ff);
    target = path.substr(0, path.find_last_of(L'\\') + 1) + fd.cFileName;
  }
  const std::wstring fresh = Beside(target, L".new"), old = Beside(target, L".old");
  auto fail = [&](const char* what, DWORD code) {
    Fail(err, what, code);
    DeleteFileW(fresh.c_str());
    return code == ERROR_ACCESS_DENIED || code == ERROR_WRITE_PROTECT || code == ERROR_PRIVILEGE_NOT_HELD ? Install::NoAccess
                                                                                                          : Install::Failed;
  };
  HANDLE f = CreateFileW(fresh.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return fail("cannot write into the game folder", GetLastError());
  DWORD put = 0;
  bool ok = WriteFile(f, data.data(), (DWORD)data.size(), &put, nullptr) && put == data.size() && FlushFileBuffers(f);
  DWORD code = ok ? 0 : GetLastError();
  CloseHandle(f);
  if (!ok) return fail("cannot write the new file", code);
  std::string back;
  if (!ReadAll(fresh, &back) || back != data) return fail("the written file is not the same", GetLastError());
  if (!MoveFileExW(target.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING)) return fail("cannot rename the old file", GetLastError());
  if (!MoveFileExW(fresh.c_str(), target.c_str(), 0)) {
    code = GetLastError();
    if (!MoveFileExW(old.c_str(), target.c_str(), 0)) return fail("cannot put the new file in place, NOR the old one back", GetLastError());
    return fail("cannot put the new file in place", code);
  }
  return Install::Ok;
}

bool CleanUp(const std::wstring& target) {
  bool clean = true;
  if (GetFileAttributesW(target.c_str()) == INVALID_FILE_ATTRIBUTES) return clean;  // never the only copy left
  for (const wchar_t* ext : {L".old", L".new"}) {
    std::wstring p = Beside(target, ext);
    if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
    if (!DeleteFileW(p.c_str())) clean = false;
  }
  return clean;
}

}  // namespace updnet
