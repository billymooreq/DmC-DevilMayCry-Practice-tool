#include "updater.h"

#include <windows.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>

#include "config.h"
#include "log.h"
#include "menu.h"
#include "update_net.h"
#include "util.h"
#include "version.h"

namespace updater {
namespace {

constexpr size_t kMaxJson = 2 << 20, kMaxSha = 4096, kMaxDll = 64 << 20;
constexpr int kCheckMs = 5000, kDownloadMs = 15000;

std::mutex g_mu;  // g_view, g_release
View g_view;
updnet::Release g_release;
std::atomic<bool> g_asked{false};
std::atomic<int> g_percent{0};
updnet::Source g_source = updnet::kGitHub;
std::string g_version = kToolVersion;

// Our own file, whatever it is called.
std::wstring OwnPath() {
  HMODULE m = nullptr;
  wchar_t p[MAX_PATH * 2] = {};
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     (LPCWSTR)&OwnPath, &m);
  DWORD n = GetModuleFileNameW(m, p, MAX_PATH * 2);
  return n && n < MAX_PATH * 2 ? p : L"";
}

#ifdef DMCPT_UPDATE_TEST
// Test build only (build.ps1 -UpdateTest): DmCPT_update_test.txt next to the exe = address of the release JSON,
// beginning of the download addresses, version to pretend, "click" = press the button by itself. The released DLL has no
// such way in.
bool g_testClick = false;
void TestSource() {
  FILE* f = _wfopen(util::InExeDir(L"DmCPT_update_test.txt").c_str(), L"r");
  if (!f) return;
  char a[512] = "", b[512] = "", c[64] = "", d[16] = "";
  int n = fscanf_s(f, "%511s %511s %63s %15s", a, (unsigned)sizeof a, b, (unsigned)sizeof b, c, (unsigned)sizeof c, d,
                   (unsigned)sizeof d);
  fclose(f);
  if (n >= 2) g_source = {a, b, false};
  if (n >= 3) g_version = c;
  g_testClick = !strcmp(d, "click");
  LOG("updater: TEST BUILD, source %s, this version %s", g_source.api.c_str(), g_version.c_str());
}
#endif

void Check() {
  ULONGLONG t0 = GetTickCount64();
  std::string body, err;
  updnet::Release r;
  bool ok = updnet::Fetch(g_source, g_source.api, kMaxJson, kCheckMs, &body, &err) &&
            updnet::ParseRelease(g_source, body, &r, &err);
  unsigned ms = (unsigned)(GetTickCount64() - t0);
  if (!ok) {
    LOG("updater: no answer about the newest version: %s, %u ms", err.c_str(), ms);
    return;
  }
  bool newer = updnet::CompareVersions(r.version, g_version) > 0;
  bool files = !r.dllUrl.empty() && !r.shaUrl.empty();
  LOG("updater: newest release v%s, this is v%s: %s (%u ms)", r.version.c_str(), g_version.c_str(),
      !newer ? "up to date" : files ? "UPDATE! is shown" : "newer, but without files for the tool", ms);
  if (!newer || !files) return;
  std::lock_guard<std::mutex> lk(g_mu);
  g_release = r;
  g_view.version = r.version;
  g_view.state = State::Available;
#ifdef DMCPT_UPDATE_TEST
  if (g_testClick) std::thread([] { Sleep(500), Click(); }).detach();
#endif
}

void CheckOnce() {
  if (g_asked.exchange(true)) return;
  std::thread(Check).detach();
}

void Tell(const std::string& s, bool ok) {
  menu::Toast(s);
  menu::Notice(s, ok);  // the menu may be closed by now
}

void Failed(const char* what, const std::string& why) {
  LOG("updater: update failed: %s [%s]", what, why.c_str());
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_view.state = State::Available;
    g_view.error = what;
  }
  Tell(std::string("Not updated: ") + what, false);
}

void Download(updnet::Release r) {
  std::string sha, dll, err;
  LOG("updater: downloading v%s", r.version.c_str());
  if (!updnet::Fetch(g_source, r.shaUrl, kMaxSha, kDownloadMs, &sha, &err) ||
      !updnet::Fetch(g_source, r.dllUrl, kMaxDll, kDownloadMs, &dll, &err, &g_percent))
    return Failed("the download did not work, try again later", err);
  std::string want = updnet::HashFromShaFile(sha), got = updnet::Sha256(dll);
  if (want.empty() || got != want || (!r.digest.empty() && got != r.digest) || dll.compare(0, 2, "MZ") != 0)
    return Failed("the downloaded file is damaged", "sha256 " + got + ", published " + want + ", GitHub " + r.digest);
  std::wstring own = OwnPath();
  updnet::Install res = own.empty() ? updnet::Install::Failed : updnet::Swap(own, dll, &err);
  if (res == updnet::Install::NoAccess) return Failed("the game folder is write-protected", err);
  if (res != updnet::Install::Ok) return Failed("could not replace dinput8.dll", err);
  LOG("updater: v%s is in place (%zu bytes, sha256 %s), works after a restart", r.version.c_str(), dll.size(), got.c_str());
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_view.state = State::Done;
    g_view.error.clear();
  }
  Tell("v" + r.version + " is ready. Restart the game to finish", true);
}

}  // namespace

void Start() {
#ifdef DMCPT_UPDATE_TEST
  TestSource();
#endif
  std::thread([] {  // the game that was closed for the update may still hold the old file for a moment
    std::wstring own = OwnPath();
    for (int i = 0; i < 10 && !own.empty() && !updnet::CleanUp(own); ++i) Sleep(1000);
  }).detach();
  if (g_cfg.checkUpdates) CheckOnce();
  else LOG("updater: the check is off in Settings");
}

void SettingChanged() {
  LOG("updater: Check for updates %s", g_cfg.checkUpdates ? "on" : "off");
  if (g_cfg.checkUpdates) CheckOnce();
}

View Get() {
  std::lock_guard<std::mutex> lk(g_mu);
  View v = g_view;
  v.percent = g_percent;
  if (!g_cfg.checkUpdates && v.state == State::Available) v.state = State::None;
  return v;
}

void Click() {
  updnet::Release r;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_view.state == State::Done) {
      menu::Toast("Restart the game to finish the update");
      return;
    }
    if (g_view.state != State::Available) return;
    g_view.state = State::Downloading;
    g_view.error.clear();
    g_percent = 0;
    r = g_release;
  }
  std::thread(Download, r).detach();
}

}  // namespace updater
