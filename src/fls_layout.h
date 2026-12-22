#pragma once
// #32: where Windows keeps the FLS slots of a thread (TEB.FlsData). Not documented and it differs between Windows
// builds, so it is found, not assumed: a few own FLS indices get marker values, the markers are looked for behind
// TEB.FlsData, and then EVERY slot read that way must equal FlsGetValue. Header only: also built into tests/fls_test.
// No layout found: ApiRead / ApiPut below need none (Windows itself reads and writes the other thread's slots).
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace flsl {

constexpr uint32_t kMaxIndex = 4080;  // Windows 10 2004+: indices 1..4079; older: 127

struct Layout {
  bool flat = false;    // true: the slots are one array inside FlsData; false: chunks of 16, 32, 64... slots
  uint32_t ptrOff = 0;  // FlsData + ptrOff: the first chunk pointer (flat: slot 0)
  uint32_t head = 0;    // words before the first slot of a chunk
};

// Slot number -> chunk and place in it (chunk k holds 16 << k slots).
inline void Place(uint32_t index, int* chunk, uint32_t* pos) {
  uint32_t n = index + 16;
  int k = 0;
  while ((32u << k) <= n) ++k;
  *chunk = k;
  *pos = n - (16u << k);
}

// Address of a slot's word, 0 = this thread has no such chunk yet. read(addr, uint32_t&) -> bool.
template <class R>
uintptr_t Cell(const Layout& l, uintptr_t fd, uint32_t index, R&& read) {
  if (l.flat) return index < 128 ? fd + l.ptrOff + index * 4 : 0;
  int k;
  uint32_t pos, c = 0;
  Place(index, &k, &pos);
  if (k > 7 || !read(fd + l.ptrOff + k * 4, c) || c < 0x10000) return 0;
  return (uintptr_t)c + (l.head + pos) * 4;
}

struct Probe {
  uint32_t index, value;
};

// probes: own indices with unique values set on this thread. get(index) = FlsGetValue. "" = found, else why not.
template <class R, class G>
std::string Find(uintptr_t fd, const std::vector<Probe>& probes, R&& read, G&& get, Layout* out) {
  if (!fd || probes.empty()) return "no FlsData / no probes";
  std::vector<Layout> tries;
  for (uint32_t off = 0; off <= 0x80; off += 4)
    for (uint32_t head = 0; head <= 4; ++head) tries.push_back({false, off, head});
  for (uint32_t off = 0; off <= 0x40; off += 4) tries.push_back({true, off, 0});
  int hits = 0;
  Layout found;
  std::string bad;
  for (const Layout& l : tries) {
    bool ok = true;
    for (const Probe& p : probes) {
      uint32_t v = 0;
      uintptr_t c = Cell(l, fd, p.index, read);
      if (!c || !read(c, v) || v != p.value) {
        ok = false;
        break;
      }
    }
    if (!ok) continue;
    for (uint32_t i = 1; i < (l.flat ? 128u : kMaxIndex) && ok; ++i) {  // every slot, not only ours
      uintptr_t c = Cell(l, fd, i, read);
      uint32_t v = 0, want = get(i);
      if (c && !read(c, v)) ok = false;
      if (v != want) ok = false;
      if (!ok) {
        char b[96];
        snprintf(b, sizeof b, "slot %u reads %08X, FlsGetValue %08X", i, v, want);
        bad = b;
      }
    }
    if (ok) found = l, ++hits;
  }
  if (hits != 1) return hits ? "more than one layout fits" : bad.empty() ? "markers not found" : bad;
  *out = found;
  return "";
}

// Another thread's slots without knowing the layout: this thread's TEB.FlsData points at that thread's data for a
// moment, so FlsGetValue / FlsSetValue work on it. Nothing in between may use this thread's own FLS (no CRT calls).
constexpr uintptr_t kTebFlsData = 0xFB4;  // 32-bit TEB
inline volatile uintptr_t& MyFlsData() { return *(volatile uintptr_t*)((uintptr_t)NtCurrentTeb() + kTebFlsData); }

inline bool ApiRead(uintptr_t fd, uintptr_t (&out)[kMaxIndex]) {
  volatile uintptr_t& mine = MyFlsData();
  uintptr_t own = mine;
  DWORD err = GetLastError();
  bool ok = false;
  __try {
    mine = fd;
    out[0] = 0;
    for (uint32_t i = 1; i < kMaxIndex; ++i) out[i] = (uintptr_t)FlsGetValue(i);
    ok = true;
  } __except (mine = own, EXCEPTION_EXECUTE_HANDLER) {
  }
  mine = own;
  SetLastError(err);
  return ok;
}

// Only for a slot that has or had a value (its chunk exists): then Windows allocates nothing.
inline bool ApiPut(uintptr_t fd, uint32_t index, uintptr_t value) {
  volatile uintptr_t& mine = MyFlsData();
  uintptr_t own = mine;
  DWORD err = GetLastError();
  bool ok = false;
  __try {
    mine = fd;
    ok = FlsSetValue(index, (void*)value) && (uintptr_t)FlsGetValue(index) == value;
  } __except (mine = own, EXCEPTION_EXECUTE_HANDLER) {
  }
  mine = own;
  SetLastError(err);
  return ok;
}

// Does the above work on this Windows? Tried on a helper thread of our own. "" = yes, else why not.
inline std::string ApiCheck() {
  struct Help {
    DWORD index;
    HANDLE ready, go;
    uintptr_t fd, seen;
  };
  Help* h = new Help{FlsAlloc(nullptr), CreateEventW(nullptr, TRUE, FALSE, nullptr),
                     CreateEventW(nullptr, TRUE, FALSE, nullptr), 0, 0};
  if (h->index == FLS_OUT_OF_INDEXES || !h->ready || !h->go) return "no free slot / event";  // (leaks a few bytes)
  const uintptr_t kMine = 0x5AFE1001, kHis = 0x5AFE2001, kNew = 0x5AFE3001;
  FlsSetValue(h->index, (void*)kMine);
  HANDLE th = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
    Help* h = (Help*)p;
    FlsSetValue(h->index, (void*)0x5AFE2001);
    h->fd = MyFlsData();
    SetEvent(h->ready);
    WaitForSingleObject(h->go, INFINITE);
    h->seen = (uintptr_t)FlsGetValue(h->index);
    return 0;
  }, h, 0, nullptr);
  if (!th) return "no helper thread";
  if (WaitForSingleObject(h->ready, 3000) != WAIT_OBJECT_0) {  // it may still start later: h stays allocated
    SetEvent(h->go);
    CloseHandle(th);
    return "the helper thread did not start";
  }
  static uintptr_t v[kMaxIndex];
  std::string bad;
  if (!h->fd || h->fd == MyFlsData()) bad = "no own FlsData per thread";
  else if (!ApiRead(h->fd, v) || v[h->index] != kHis) bad = "the other thread's value is not read";
  else if (!ApiPut(h->fd, h->index, kNew)) bad = "the other thread's value is not written";
  else if ((uintptr_t)FlsGetValue(h->index) != kMine) bad = "the own value changed";
  SetEvent(h->go);
  bool ended = WaitForSingleObject(th, 3000) == WAIT_OBJECT_0;
  CloseHandle(th);
  if (!ended) return "the helper thread did not end";
  if (bad.empty() && h->seen != kNew) bad = "the other thread does not see the new value";
  FlsSetValue(h->index, nullptr);
  FlsFree(h->index);
  CloseHandle(h->ready);
  CloseHandle(h->go);
  delete h;
  return bad;
}

}  // namespace flsl
