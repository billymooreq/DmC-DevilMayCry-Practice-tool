#include "cuesound.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "log.h"

namespace cuesound {
namespace {

struct Cue {
  Kind kind;
  double at;
  float vol;
  bool started = false;
  uint64_t from = 0;  // stream frame it starts at
};

std::mutex g_mu;  // g_cues, g_status
std::vector<Cue> g_cues;
std::string g_status = "not started";
std::atomic<bool> g_want{false}, g_thread{false};

double Length(Kind k) { return k == kTick ? 0.03 : k == kFirst ? 0.10 : 0.22; }

float Wave(Kind k, double t) {
  constexpr double w = 6.283185307179586;
  double in = std::min(1.0, t / 0.001);  // 1 ms fade-in: no click of its own
  if (k == kTick) return (float)(0.35 * in * std::exp(-t * 160) * std::sin(w * 1800 * t));
  if (k == kFirst) return (float)(0.50 * in * std::exp(-t * 45) * std::sin(w * 1175 * t));
  return (float)(in * std::exp(-t * 18) * (0.5 * std::sin(w * 1568 * t) + 0.25 * std::sin(w * 3136 * t)));
}

template <class T>
void Drop(T*& p) {
  if (p) p->Release();
  p = nullptr;
}

struct Stream {
  IMMDeviceEnumerator* en = nullptr;
  IMMDevice* dev = nullptr;
  IAudioClient* cl = nullptr;
  IAudioRenderClient* out = nullptr;
  IAudioClock* clock = nullptr;
  WAVEFORMATEX* fmt = nullptr;
  HANDLE ev = nullptr;
  UINT32 size = 0;
  UINT64 freq = 0, written = 0;
  bool isFloat = false;

  HRESULT Open() {
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
    if (SUCCEEDED(hr)) hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
    if (SUCCEEDED(hr)) hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&cl);
    if (SUCCEEDED(hr)) hr = cl->GetMixFormat(&fmt);
    if (SUCCEEDED(hr)) hr = cl->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, fmt, nullptr);
    if (SUCCEEDED(hr)) hr = cl->GetBufferSize(&size);
    if (SUCCEEDED(hr)) hr = cl->GetService(IID_PPV_ARGS(&out));
    if (SUCCEEDED(hr)) hr = cl->GetService(IID_PPV_ARGS(&clock));
    if (SUCCEEDED(hr)) hr = clock->GetFrequency(&freq);
    if (SUCCEEDED(hr)) {
      ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      hr = cl->SetEventHandle(ev);
    }
    if (FAILED(hr)) return hr;
    WORD tag = fmt->wFormatTag;
    if (tag == WAVE_FORMAT_EXTENSIBLE) tag = (WORD)((WAVEFORMATEXTENSIBLE*)fmt)->SubFormat.Data1;
    isFloat = tag == WAVE_FORMAT_IEEE_FLOAT && fmt->wBitsPerSample == 32;
    if (!isFloat && !(tag == WAVE_FORMAT_PCM && fmt->wBitsPerSample == 16)) return AUDCLNT_E_UNSUPPORTED_FORMAT;
    return cl->Start();
  }

  HRESULT Fill() {
    UINT32 pad = 0;
    HRESULT hr = cl->GetCurrentPadding(&pad);
    UINT32 n = SUCCEEDED(hr) ? size - pad : 0;
    if (FAILED(hr) || !n) return hr;
    BYTE* buf = nullptr;
    hr = out->GetBuffer(n, &buf);
    if (FAILED(hr)) return hr;
    memset(buf, 0, n * fmt->nBlockAlign);
    const double rate = fmt->nSamplesPerSec;
    // when the first frame of this block is heard
    UINT64 pos = 0, at = 0;
    double start = Now() + pad / rate;
    if (clock->GetPosition(&pos, &at) == S_OK && pos > 0 && freq)
      start = at / 1e7 + ((double)written - (double)pos / freq * rate) / rate;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      for (size_t i = 0; i < g_cues.size();) {
        Cue& c = g_cues[i];
        if (!c.started) {
          double d = (c.at - start) * rate;
          if (d >= n) {  // a later block
            ++i;
            continue;
          }
          double late = std::max(0.0, -d / rate);
          static double lateMs[3] = {};
          static unsigned played[3] = {};
          lateMs[c.kind] = late * 1000, ++played[c.kind];
          char b[200];
          snprintf(b, sizeof b, "running, %u Hz, delay %.0f ms, played (last one late by ms): first window %u (%.0f), tick %u (%.0f), "
                   "second window %u (%.0f)", (unsigned)fmt->nSamplesPerSec, (start - Now()) * 1000, played[kFirst],
                   lateMs[kFirst], played[kTick], lateMs[kTick], played[kDing], lateMs[kDing]);
          g_status = b;
          if (late > 0.08) {
            g_cues.erase(g_cues.begin() + i);
            continue;
          }
          c.started = true;
          c.from = written + (UINT64)std::max(0.0, d);
        }
        UINT64 len = (UINT64)(Length(c.kind) * rate);
        for (UINT32 f = 0; f < n; ++f) {
          UINT64 g = written + f;
          if (g < c.from || g >= c.from + len) continue;
          float v = Wave(c.kind, (g - c.from) / rate) * c.vol;
          for (int ch = 0; ch < std::min<int>(2, fmt->nChannels); ++ch) {
            if (isFloat) {
              ((float*)buf)[f * fmt->nChannels + ch] += v;
            } else {
              short& s = ((short*)buf)[f * fmt->nChannels + ch];
              s = (short)std::clamp((int)s + (int)(v * 32767), -32768, 32767);
            }
          }
        }
        if (c.from + len <= written + n) g_cues.erase(g_cues.begin() + i);
        else ++i;
      }
    }
    written += n;
    return out->ReleaseBuffer(n, 0);
  }

  void Close() {
    if (cl) cl->Stop();
    Drop(clock), Drop(out), Drop(cl), Drop(dev), Drop(en);
    if (fmt) CoTaskMemFree(fmt);
    if (ev) CloseHandle(ev);
    *this = {};
  }
};

void SetStatus(const char* s) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_status = s;
}

void Loop() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
  Stream s;
  bool logged = false;
  for (;;) {
    while (!g_want) Sleep(50);
    HRESULT hr = s.Open();
    if (SUCCEEDED(hr)) {
      LOG("cuesound: on, %u Hz, buffer %.0f ms", (unsigned)s.fmt->nSamplesPerSec, 1000.0 * s.size / s.fmt->nSamplesPerSec);
      SetStatus("running, no sound yet");
      logged = false;
      while (g_want && SUCCEEDED(hr)) {
        WaitForSingleObject(s.ev, 100);
        hr = s.Fill();
      }
    }
    s.Close();
    if (FAILED(hr)) {  // no device, or it was unplugged / changed: try again
      if (!logged) LOG("cuesound: no sound, %08X", (unsigned)hr);
      logged = true;
      SetStatus("no sound device");
      Sleep(1000);
    } else {
      SetStatus("off");
    }
  }
}

}  // namespace

double Now() {
  static LARGE_INTEGER f = [] {
    LARGE_INTEGER x;
    QueryPerformanceFrequency(&x);
    return x;
  }();
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return (double)c.QuadPart / (double)f.QuadPart;
}

void Want(bool on, int user) {
  static std::atomic<unsigned> users{0};
  unsigned bit = 1u << user;
  unsigned now = on ? users.fetch_or(bit) | bit : users.fetch_and(~bit) & ~bit;
  on = now != 0;
  if (on && !g_thread.exchange(true)) std::thread(Loop).detach();
  if (g_want.exchange(on) && !on) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_cues.clear();
  }
}

void Play(Kind k, double heardAt, float volume) {
  if (!g_want || volume <= 0) return;
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_cues.size() < 16) g_cues.push_back({k, heardAt, volume});
}

void Cancel() {
  std::lock_guard<std::mutex> lk(g_mu);
  g_cues.erase(std::remove_if(g_cues.begin(), g_cues.end(), [](const Cue& c) { return !c.started; }), g_cues.end());
}

std::string Status() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_status;
}

}  // namespace cuesound
