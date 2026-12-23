#pragma once
#include <atomic>
#include <string>

// The parts of the updater (#38) that know nothing about the menu or the game: one HTTPS request, the release list,
// SHA-256, swapping the DLL file. Also built into the offline test (tests/update_test.cpp).
namespace updnet {

// Where updates come from. The tool only ever uses kGitHub; tests point it at a local server.
struct Source {
  std::string api;        // JSON of the newest release
  std::string downloads;  // every downloaded file's address must start with this
  bool githubOnly = true; // HTTPS only, and only GitHub's own hosts (also after a redirect)
};
extern const Source kGitHub;

// GET. Redirects are followed (never from HTTPS to HTTP). false: *err says why (for the log). timeoutMs is per step
// (connect, send, each read). percent (may be null) goes 0..100 when the size is known.
bool Fetch(const Source& src, const std::string& url, size_t maxBytes, int timeoutMs, std::string* body,
           std::string* err, std::atomic<int>* percent = nullptr);

struct Release {
  std::string version;  // "2.3.0" (the tag without its "v")
  std::string dllUrl;   // asset dinput8.dll
  std::string shaUrl;   // asset dinput8.dll.sha256
  std::string digest;   // GitHub's own SHA-256 of the dll, when the list has one (hex, "" = none)
};
bool ParseRelease(const Source& src, const std::string& json, Release* out, std::string* err);
// The first 64 hex digits of a .sha256 file ("" = none), upper case.
std::string HashFromShaFile(const std::string& text);
std::string Sha256(const std::string& data);  // upper case hex
// "2.10.0" against "2.9.1": < 0, 0, > 0. A leading "v" is ignored.
int CompareVersions(const std::string& a, const std::string& b);

enum class Install { Ok, NoAccess, Failed };
// Puts `data` in place of the file at `path`, also while that DLL is loaded: <name>.new is written and read back,
// the file is renamed to <name>.old, .new to its name. On an error everything is put back. *err is for the log.
Install Swap(const std::wstring& path, const std::string& data, std::string* err);
// Next start: removes <name>.old / .new left by Swap. true = nothing is left.
bool CleanUp(const std::wstring& target);

}  // namespace updnet
