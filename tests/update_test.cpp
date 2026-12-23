// Offline test of the updater's parts (src/update_net.cpp).
//   update_test.exe                            versions, release list, SHA-256, swapping a DLL that is loaded
//   update_test.exe get <url> <sha256>         a real download from GitHub through the same code and address rules
#include <windows.h>

#include <cstdio>
#include <string>

#include "update_net.h"

static int g_fail = 0;
static void Check(bool ok, const char* what) {
  printf("[%s] %s\n", ok ? " OK " : "FAIL", what);
  if (!ok) ++g_fail;
}

static std::string Read(const std::wstring& p) {
  std::string s;
  if (FILE* f = _wfopen(p.c_str(), L"rb")) {
    char b[65536];
    for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;) s.append(b, n);
    fclose(f);
  }
  return s;
}
static bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

// the DLL's name as it is on the disk
static std::wstring Name(const std::wstring& dir) {
  WIN32_FIND_DATAW fd{};
  HANDLE h = FindFirstFileW((dir + L"*.dll").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) FindClose(h);
  return fd.cFileName;
}

int main(int argc, char** argv) {
  using namespace updnet;
  std::string err, body;
  if (argc == 4 && !strcmp(argv[1], "get")) {
    bool ok = Fetch(kGitHub, argv[2], 64 << 20, 15000, &body, &err);
    printf("%s, %zu bytes, %s\n", ok ? "downloaded" : err.c_str(), body.size(), Sha256(body).c_str());
    Check(ok && _stricmp(Sha256(body).c_str(), argv[3]) == 0, "real download, SHA-256 as published");
    return g_fail;
  }

  Check(CompareVersions("2.10.0", "2.9.1") > 0 && CompareVersions("v2.2.0", "2.2.0") == 0 && CompareVersions("2.1.9", "2.2.0") < 0 &&
            CompareVersions("2.2", "2.2.0") == 0 && CompareVersions("2.2.0.1", "2.2.0") > 0,
        "versions compare as numbers");
  Check(Sha256("abc") == "BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD", "SHA-256 of \"abc\"");
  std::string h(64, 'a');
  Check(HashFromShaFile(h + "  dinput8.dll\n") == std::string(64, 'A') && HashFromShaFile("not a hash").empty() &&
            HashFromShaFile(h + "a").empty(),
        ".sha256 file");

  const std::string base = kGitHub.downloads + "v9.0.0/";
  auto rel = [&](const std::string& url, const std::string& tag) {
    return "{\"tag_name\":\"" + tag + "\",\"assets\":[{\"name\":\"dinput8.dll\",\"browser_download_url\":\"" + url +
           "dinput8.dll\",\"digest\":\"sha256:" + h + "\"},{\"name\":\"dinput8.dll.sha256\",\"browser_download_url\":\"" + url +
           "dinput8.dll.sha256\"}]}";
  };
  Release r;
  Check(ParseRelease(kGitHub, rel(base, "v9.0.0"), &r, &err) && r.version == "9.0.0" && r.dllUrl == base + "dinput8.dll" &&
            !r.shaUrl.empty() && r.digest == std::string(64, 'A'),
        "release list");
  Check(ParseRelease(kGitHub, rel("https://github.com/somebody/else/releases/download/v9.0.0/", "v9.0.0"), &r, &err) && r.dllUrl.empty(),
        "files of another repository are ignored");
  Check(!ParseRelease(kGitHub, "{}", &r, &err) && !ParseRelease(kGitHub, "<html>", &r, &err) && !ParseRelease(kGitHub, rel(base, "latest"), &r, &err),
        "broken answers are refused");
  Check(!Fetch(kGitHub, "http://github.com/", 100, 1000, &body, &err) && !Fetch(kGitHub, "https://example.com/", 100, 1000, &body, &err) &&
            !Fetch(kGitHub, "https://github.com.example.com/", 100, 1000, &body, &err),
        "plain HTTP and other hosts are refused before any request");

  // a DLL that is loaded right now
  wchar_t tmp[MAX_PATH], sys[MAX_PATH];
  GetTempPathW(MAX_PATH, tmp);
  GetSystemDirectoryW(sys, MAX_PATH);
  std::wstring dir = std::wstring(tmp) + L"dmcpt_update_test_" + std::to_wstring(GetCurrentProcessId()) + L"\\";
  CreateDirectoryW(dir.c_str(), nullptr);
  std::wstring dll = dir + L"dinput8.dll", old = dir + L"dinput8.old", fresh = dir + L"dinput8.new";
  CopyFileW((std::wstring(sys) + L"\\version.dll").c_str(), dll.c_str(), FALSE);
  const std::string was = Read(dll);
  HMODULE m = LoadLibraryW(dll.c_str());
  Check(m != nullptr && !DeleteFileW(dll.c_str()), "the DLL is loaded and cannot be deleted");
  Check(Swap(dir + L"DINPUT8.dll", "MZ new", &err) == Install::Ok && Name(dir) == L"dinput8.dll" && Read(dll) == "MZ new" && Read(old) == was && !Exists(fresh), "swapped while loaded, the old one kept as .old");
  Check(!CleanUp(dll) && Exists(old), ".old cannot go while it is loaded");
  FreeLibrary(m);
  Check(CleanUp(dll) && !Exists(old) && Read(dll) == "MZ new", ".old is gone after a restart, the new one stays");

  // somebody holds the file: nothing may change
  HANDLE hold = CreateFileW(dll.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  Check(Swap(dll, "MZ other", &err) != Install::Ok && !Exists(fresh) && !Exists(old), "locked file: refused, nothing left behind");
  printf("       (%s)\n", err.c_str());
  CloseHandle(hold);
  Check(Read(dll) == "MZ new", "locked file: unchanged");
  // no right to write into the folder
  std::wstring deny = L"icacls \"" + dir.substr(0, dir.size() - 1) + L"\" /deny *S-1-1-0:(WD,AD) >nul", allow = L"icacls \"" + dir.substr(0, dir.size() - 1) + L"\" /remove:d *S-1-1-0 >nul";
  _wsystem(deny.c_str());
  Check(Swap(dll, "MZ other", &err) == Install::NoAccess && Read(dll) == "MZ new", "write-protected folder: told so, unchanged");
  printf("       (%s)\n", err.c_str());
  _wsystem(allow.c_str());
  DeleteFileW(dll.c_str());
  Check(RemoveDirectoryW(dir.c_str()) != 0, "nothing else is left in the folder");

  printf("%s: %d failure(s)\n", g_fail ? "FAILED" : "PASSED", g_fail);
  return g_fail;
}
