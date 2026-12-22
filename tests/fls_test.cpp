// #32: the FLS layout finder on this Windows (real slots of several threads) and on made-up layouts.
#include <windows.h>

#include <map>

#include "fls_layout.h"

static bool Read(uintptr_t a, uint32_t& v) {
  __try {
    v = *(volatile uint32_t*)a;
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}
static int g_fail = 0;
static void Check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok  " : "FAIL", what);
  g_fail += !ok;
}

struct Fake {  // FlsData with the chunk pointers at ptrOff, `head` words before the slots
  std::vector<uint32_t> fd = std::vector<uint32_t>(64, 0);
  std::vector<std::vector<uint32_t>> ch;
  std::map<uint32_t, uint32_t> vals;
  Fake(bool flat, uint32_t ptrOff, uint32_t head, int chunks) {
    if (flat) fd.assign(256, 0);
    for (int k = 0; k < chunks && !flat; ++k) ch.push_back(std::vector<uint32_t>((16u << k) + head + 8, 0));
    for (size_t k = 0; k < ch.size(); ++k) fd[ptrOff / 4 + k] = (uint32_t)(uintptr_t)ch[k].data();
    uint32_t top = flat ? 128 : (16u << chunks) - 16;
    for (uint32_t i = 1; i < top; i += 3) vals[i] = 0xABC00000 + i * 16;
    for (auto& [i, v] : vals) {
      int k;
      uint32_t p;
      flsl::Place(i, &k, &p);
      (flat ? fd[ptrOff / 4 + i] : ch[k][head + p]) = v;
    }
  }
  std::string Run(flsl::Layout* l) {
    std::vector<flsl::Probe> pr;
    for (uint32_t i : {4u, 16u, 25u}) pr.push_back({i, vals[i]});
    return flsl::Find((uintptr_t)fd.data(), pr, Read, [&](uint32_t i) { return vals.count(i) ? vals[i] : 0u; }, l);
  }
};

int main() {
  DWORD idx[40];
  std::vector<flsl::Probe> pr;
  for (int i = 0; i < 40; ++i) {
    idx[i] = FlsAlloc(nullptr);
    FlsSetValue(idx[i], (void*)(uintptr_t)(0x5AFE0001u + i * 0x100));
    pr.push_back({idx[i], 0x5AFE0001u + i * 0x100});
  }
  uintptr_t fd = *(uintptr_t*)((uintptr_t)NtCurrentTeb() + 0xFB4);
  flsl::Layout l;
  std::string why = flsl::Find(fd, pr, Read, [](uint32_t i) { return (uint32_t)(uintptr_t)FlsGetValue(i); }, &l);
  printf("this Windows: %s flat %d ptrOff 0x%X head %u (indices %lu..%lu)\n", why.empty() ? "found" : why.c_str(), l.flat,
         l.ptrOff, l.head, idx[0], idx[39]);
  Check(why.empty(), "this Windows");
  struct {
    bool flat;
    uint32_t off, head;
  } cs[] = {{false, 8, 1}, {false, 12, 1}, {false, 16, 0}, {false, 0x20, 2}, {true, 8, 0}, {true, 0x10, 0}};
  for (auto& c : cs) {
    Fake f(c.flat, c.off, c.head, 3);
    flsl::Layout r;
    std::string w = f.Run(&r);
    char b[96];
    snprintf(b, sizeof b, "made-up flat %d ptrOff 0x%X head %u -> %s", c.flat, c.off, c.head, w.empty() ? "found" : w.c_str());
    Check(w.empty() && r.flat == c.flat && r.ptrOff == c.off && r.head == c.head, b);
  }
  {
    Fake f(false, 8, 1, 3);
    f.ch[1][5] ^= 0x10;  // one slot somewhere else than FlsGetValue says: must be refused
    flsl::Layout r;
    Check(!f.Run(&r).empty(), "one wrong slot is refused");
    Fake g(false, 0x90, 1, 3);  // outside the searched range: must be refused
    Check(!g.Run(&r).empty(), "an unknown layout is refused");
  }
  {  // no layout needed: Windows reads / writes another thread's slots
    std::string w = flsl::ApiCheck();
    Check(w.empty(), ("another thread's slots through FlsGetValue / FlsSetValue" + (w.empty() ? "" : ": " + w)).c_str());
    static uintptr_t v[flsl::kMaxIndex];
    bool same = flsl::ApiRead(flsl::MyFlsData(), v);
    for (uint32_t i = 1; i < flsl::kMaxIndex; ++i) same &= v[i] == (uintptr_t)FlsGetValue(i);
    Check(same, "ApiRead = FlsGetValue on this thread");
    Check(!flsl::ApiRead(0x10, v) && flsl::MyFlsData() == fd, "a bad address is refused, own FlsData back");
  }
  printf("%s\n", g_fail ? "FAILED" : "ALL OK");
  return g_fail;
}
