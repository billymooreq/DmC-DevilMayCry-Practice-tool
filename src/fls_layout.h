#pragma once
// #32: where Windows keeps the FLS slots of a thread (TEB.FlsData). Not documented and it differs between Windows
// builds, so it is found, not assumed: a few own FLS indices get marker values, the markers are looked for behind
// TEB.FlsData, and then EVERY slot read that way must equal FlsGetValue. Header only: also built into tests/fls_test.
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

}  // namespace flsl
