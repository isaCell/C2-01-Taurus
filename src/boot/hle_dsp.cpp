// The firmware decodes and mixes all audio on the MCU (audio server, task 0x23; mixer at 0xF0144800..0xF014D000). The DSP only
// receives finished PCM through ring buffers in shared memory and says how far it has read. This file plays that DSP.
//
// ISI messages to device 0x0C, resource 0xF3 (body: byte 0 = stream, byte 1 = message id, then big-endian fields; reply id = id + 1):
//   30 init            -> 31: +4 four buffer offsets, +0x14 their sizes, +0x24 offset and +0x28 size of the fifth (32 bit). Until this answer the mixer never runs.
//   32 open buffer     -> 33: +4 status (1 = error)
//   34 data written    -> 35: +2 buffer, +4 read position, when that many blocks have been played.
//                             Request: +2 buffer, +4 write position (up to 16 blocks may be waiting), +8 number of blocks
//   36 want input data -> 37: +2 buffer, +4 write position (microphone side; the buffer stays silent)
//   3B connect / 3D disconnect -> 3C / 3E: +2 echoed, +4 status; 3F stream parameters -> 40: +2 status; 51 effects -> 52
// Buffer 0 carries the mixer's music (48 kHz stereo). Buffer 2 is the voice path: calls, but also AMR files and AMR sounds in Java games. The
// MCU decodes those too; the buffer gets 16-bit mono PCM at 8 kHz, 0x140 bytes = 20 ms per block.
// Offsets count from the shared-memory base at [0xD9C3E464 + 0x30]; valid range [+0x44, +0x48) = 0x140000..0x1C0000.
#include "boot/hle_dsp.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>

#include "boot/hle_inject.h"
#include "machine/raps2.h"

namespace taurus {
namespace boot {
namespace {
constexpr u32 kIsiSend = 0xF03AC42A;    // ISI client send (r0 = message); the router drops messages for the absent DSP
constexpr u32 kDspValue = 0xF05E0508;  // (id, u32* out) -> 1 if found: value the DSP publishes in shared memory
constexpr u32 kShm = 0xD9C3E464;
constexpr u32 kBlock = 0x780;           // playback block: 240 samples (24 bit in 32) left, then 240 right (5 ms at 48 kHz)
constexpr u32 kBlockSamples = kBlock / 8;
constexpr u64 kAhead = Raps2::kCpuHz * 60 / 1000;  // sound kept in hand, so that a busy guest does not cause gaps
constexpr u64 kBlockCycles = Raps2::kCpuHz / 200;
struct Buf { u32 off, size; };
// Order of message 31: playback, microphone, voice playback, voice microphone, microphone at 48 kHz.
constexpr Buf kBuf[5] = {{0x140000, 16 * kBlock}, {0x150000, 16 * kBlock}, {0x160000, 0x2800}, {0x170000, 0x2800}, {0x178000, 16 * kBlock}};

AudioSink g_sink;
// Camera: the host stands in for the sensor and draws its picture under the phone's UI layer.
bool g_cam_enabled = false;
u64 g_cam_tick = 0;  // guest time of the last frame delivered; 0 = viewfinder stopped
u32 g_captures = 0;

// The firmware's next viewfinder buffer (0 if there is none). Its content is not used: the host draws the picture.
u32 camera_fill(Raps2& m) {
  static u32 count = 0;
  u32 bufs[4] = {}, n_bufs = 0;
  for (u32 n = m.read_guest32(0xD977BF68), k = 0; n && k < 8 && n_bufs < 4; n = m.read_guest32(n + 0x10), ++k)
    if (const u32 b = m.read_guest32(n + 4)) bufs[n_bufs++] = b;
  if (!n_bufs) return 0;
  const u32 buf = bufs[count++ % n_bufs];
  g_cam_tick = m.now();
  return buf;
}

// The firmware's camera server runs as it is; only the sensor behind it is missing. These hooks answer for it.
void install_camera_c201(Raps2& m) {
  // the sensor's table of viewfinder sizes (empty without a sensor, so every request was refused)
  m.cpu.add_exec_hook(0xF048EEE0, [&m](Arm926&) {
    if (!g_cam_enabled) return false;
    static const u32 sizes[4] = {320u | 240u << 16, 240u | 320u << 16, 640u | 480u << 16, 0};
    for (u32 k = 0; k < 16; ++k) m.write_guest8(0xD9C40DBC + k, static_cast<u8>(sizes[k / 4] >> (8 * (k % 4))));
    return false;
  });
  // sensor set-up and the per-frame check succeed
  for (u32 a : {0xF0479EB2u, 0xF047A002u})
    m.cpu.add_exec_hook(a, [](Arm926& c) { if (g_cam_enabled) c.set_reg(0, 0); return false; });
  // driver event "armed": answer it with the first "frame received"
  m.cpu.add_exec_hook(0xF0476FDE, [&m](Arm926& c) {
    const u32 buf = g_cam_enabled ? camera_fill(m) : 0;
    if (!buf) return false;
    c.set_reg(0, c.reg(5));
    c.set_reg(1, buf);
    c.set_reg(2, c.reg(4) + 4);
    c.set_reg(3, 0);
    for (u32 k = 0; k < 4; ++k) m.write_guest8(c.reg(13) + k, 0);
    c.set_pc(0xF0476F0E | 1);
    return true;
  });
  // the server's 6 s "no frames" timer becomes the frame clock (10 per second) while the viewfinder runs
  m.cpu.add_exec_hook(0xF048BA1E, [&m](Arm926& c) {
    if (g_cam_enabled && (m.read_guest32(c.reg(4) + 0x2c) >> 8 & 255) == 4) c.set_reg(1, 20);
    return false;
  });
  m.cpu.add_exec_hook(0xF048B982, [&m](Arm926& c) {
    const u32 buf = g_cam_enabled ? camera_fill(m) : 0;
    if (!buf) return false;
    c.set_reg(0, c.reg(4));
    c.set_reg(1, buf);
    c.set_reg(2, c.reg(13));
    c.set_reg(3, 0);
    for (u32 k = 0; k < 4; ++k) m.write_guest8(c.reg(13) + k, 0);
    c.set_reg(14, 0xF048BA00 | 1);  // skip the clean-up that would stop the viewfinder
    c.set_pc(0xF0479F42 | 1);
    return true;
  });
  m.cpu.add_exec_hook(0xF047A2B0, [](Arm926&) { g_cam_tick = 0; return false; });  // viewfinder stopped
}
int g_bars = -1, g_percent = -1;
bool g_c201 = false;          // Nokia C2-01: the DSP answers as device 0x7C (with the modem), audio server object 0x54
u32 g_shm_base = 0;           // C2-01: shared-memory base (0 = not found yet)
u32 g_read_pos = 0;   // playback buffer: next byte to play
u64 g_play_start = 0, g_play_end = 0;  // guest time at which everything handed over so far has been played

// Voice path. While music plays, too, voice waits in g_voice and is mixed into it; otherwise it goes out directly.
constexpr u64 kVoiceCycles = Raps2::kCpuHz / 50;
u32 g_voice_pos = 0;
u64 g_voice_start = 0, g_voice_end = 0;
std::deque<s16> g_voice;      // 48 kHz mono
constexpr u32 kTaps = 16;     // input samples per output sample of the interpolator
double g_hist[kTaps] = {};

u32 be16(const u8* p) { return static_cast<u32>(p[0] << 8 | p[1]); }
u32 be32(const u8* p) { return be16(p) << 16 | be16(p + 2); }
void put32(std::vector<u8>& v, size_t at, u32 x) {
  for (int i = 0; i < 4; ++i) v[at + static_cast<size_t>(i)] = static_cast<u8>(x >> (24 - 8 * i));
}

u32 shm_base(Raps2& m) {
  // Same driver structure as on the X3-00, at another address (C2-01: 0xD9C4FDD8, base 0xE06C0000).
  return g_shm_base ? g_shm_base : m.read_guest32((g_c201 ? 0xD9C4FDD8u : kShm) + 0x30);
}

void play(Raps2& m, u32 blocks) {
  const Buf& b = kBuf[0];
  const u32 base = shm_base(m) + b.off;
  std::vector<s16> out;
  out.reserve(blocks * kBlockSamples * 2);
  for (u32 n = 0; n < blocks; ++n, g_read_pos = (g_read_pos + kBlock) % b.size) {
    u8 raw[kBlock] = {};
    m.read_guest(base + g_read_pos, raw, sizeof raw);
    auto sample = [&raw](u32 i) {
      s32 v = 0;
      std::memcpy(&v, raw + 4 * i, 4);
      return static_cast<s16>(std::clamp(v >> 8, -32768, 32767));
    };
    for (u32 i = 0; i < kBlockSamples; ++i) {
      out.push_back(sample(i));
      out.push_back(sample(i + kBlockSamples));
    }
  }
  for (size_t i = 0; i < out.size() && !g_voice.empty(); i += 2, g_voice.pop_front())
    for (size_t k = 0; k < 2; ++k) out[i + k] = static_cast<s16>(std::clamp(out[i + k] + g_voice.front(), -32768, 32767));
  if (g_sink) g_sink(out);
}

void voice_out() {  // no music to mix it into
  if (g_voice.empty()) return;
  std::vector<s16> out;
  out.reserve(g_voice.size() * 2);
  for (s16 v : g_voice) { out.push_back(v); out.push_back(v); }
  g_voice.clear();
  if (g_sink) g_sink(out);
}

// `bytes` of new voice data; `blocks` of 20 ms say the sample rate (8 kHz, or 16 kHz if a wideband codec uses the same path).
void play_voice(Raps2& m, u32 bytes, u32 blocks) {
  const Buf& b = kBuf[2];
  const u32 up = blocks && bytes / blocks == 0x280 ? 3 : 6;
  std::vector<u8> raw(bytes);
  const u32 base = shm_base(m) + b.off, first = std::min(bytes, b.size - g_voice_pos);
  m.read_guest(base + g_voice_pos, raw.data(), first);
  if (bytes > first) m.read_guest(base, raw.data() + first, bytes - first);
  g_voice_pos = (g_voice_pos + bytes) % b.size;
  for (u32 i = 0; i + 1 < bytes; i += 2) {
    std::memmove(g_hist, g_hist + 1, sizeof g_hist - sizeof g_hist[0]);
    g_hist[kTaps - 1] = static_cast<s16>(raw[i] | raw[i + 1] << 8);
    for (u32 k = 0; k < up; ++k) {  // windowed sinc between the two middle samples
      double v = 0, sum = 0;
      for (u32 t = 0; t < kTaps; ++t) {
        const double x = static_cast<double>(t) - (kTaps / 2 - 1) - static_cast<double>(k) / up, px = 3.14159265358979 * x;
        const double w = (x == 0 ? 1 : std::sin(px) / px) * (0.5 + 0.5 * std::cos(px / (kTaps / 2)));
        v += w * g_hist[t];
        sum += w;
      }
      g_voice.push_back(static_cast<s16>(std::clamp(v / sum, -32768.0, 32767.0)));
    }
  }
  if (g_play_end <= m.now()) voice_out();
}

// `n` more cycles of sound were handed over. A gap moves the start, so that end - start stays the length of the sound itself.
void advance(Raps2& m, u64& start, u64& end, u64 n) {
  const u64 from = std::max(end, m.now());
  start += from - end;
  end = from + n;
}

// Milliseconds of the open stream played so far (ids 2, 4, 6: music; 3, 7: voice). The Media player's position for AAC, AMR etc.
bool on_dsp_value(Raps2& m, Arm926& c) {
  const u32 id = c.reg(0);
  if (id < 2 || id > 8) return false;
  const bool voice = id == 3 || id == 7;
  const u64 start = voice ? g_voice_start : g_play_start, end = voice ? g_voice_end : g_play_end;
  const u32 ms = static_cast<u32>((std::max(std::min(m.now(), end), start) - start) / (Raps2::kCpuHz / 1000));
  static const bool log = std::getenv("TAURUS_DSPLOG") != nullptr;
  if (log) std::printf("DSPVAL t=%.4f id=%u -> %u ms\n", static_cast<double>(m.now()) / static_cast<double>(Raps2::kCpuHz), id, ms);
  const u8 b[4] = {static_cast<u8>(ms), static_cast<u8>(ms >> 8), static_cast<u8>(ms >> 16), static_cast<u8>(ms >> 24)};
  m.write_guest(c.reg(1), b, 4);
  c.set_reg(0, 1);
  c.set_pc(c.reg(14));
  return true;
}

bool on_send(Raps2& m, Arm926& c) {
  u8 h[8 + 140] = {};
  if (!m.read_guest(c.reg(0), h, 8) || h[3] != 0xF3) return false;
  u32 len = static_cast<u32>(h[4] | h[5] << 8);  // counted from +6; big-endian on some paths
  if (len > 140) len = be16(h + 4);
  m.read_guest(c.reg(0), h, std::min<size_t>(sizeof h, 6 + len));
  const u8* q = h + 8;
  if (g_c201 && (h[1] != 0x7C || h[7] != 0x54)) return false;
  static const bool log = std::getenv("TAURUS_DSPLOG") != nullptr;
  if (log) {
    std::printf("DSP t=%.4f <-", static_cast<double>(m.now()) / static_cast<double>(Raps2::kCpuHz));
    for (u32 i = 0; i + 2 < len && i < 32; ++i) std::printf(" %02x", q[i]);
    std::printf("\n");
  }
  std::vector<u8> r(16, 0);
  r[0] = q[0];
  r[1] = static_cast<u8>(q[1] + 1);
  u64 due = m.now() + 30000;  // 0.1 ms
  switch (q[1]) {
    case 0x30:
      r.assign(0x2C, 0);
      r[1] = 0x31;
      for (size_t i = 0; i < 5; ++i) {
        put32(r, i < 4 ? 4 + 4 * i : 0x24, kBuf[i].off);
        put32(r, i < 4 ? 0x14 + 4 * i : 0x28, kBuf[i].size);
      }
      g_play_start = g_play_end = 0;
      break;
    case 0x32:  // open (+4 = 2) or close (0)
      if (be16(q + 2) == 2) {
        g_voice_pos = 0;
        g_voice_start = g_voice_end = 0;
        std::fill(std::begin(g_hist), std::end(g_hist), 0.0);
        if (g_play_end <= m.now()) g_voice.clear();  // rest of an earlier sound that waited for music
        isi_flush(m, 0xF3, 0x35);
      }
      if (be16(q + 2) == 0 && be16(q + 4) == 2) g_play_start = g_play_end = 0;
      if (be16(q + 2) == 0) {
        g_read_pos = 0;
        voice_out();
        // The mixer needs the "played" answer for every 34, but one that arrives after the next stream was opened is counted against
        // that one, which then stalls: deliver it before the close is confirmed.
        isi_flush(m, 0xF3, 0x35);
      }
      break;
    case 0x3F: case 0x51:
      break;
    case 0x3B: case 0x3D:
      r[2] = q[2];
      r[3] = q[3];
      break;
    case 0x34: case 0x36: {
      const u32 id = be16(q + 2), pos = be32(q + 4), blocks = std::min(be16(q + 8), 16u);
      r[2] = q[2];
      r[3] = q[3];
      if (q[1] == 0x34 && id == 0) {
        play(m, blocks);
        put32(r, 4, g_read_pos);
        advance(m, g_play_start, g_play_end, blocks * kBlockCycles);
        if (g_play_end > due + kAhead) due = g_play_end - kAhead;
      } else if (q[1] == 0x34 && id == 2 && pos < kBuf[2].size) {
        const u32 bytes = (pos + kBuf[2].size - g_voice_pos) % kBuf[2].size, n = std::min(be16(q + 8), 32u);
        play_voice(m, bytes, n);
        put32(r, 4, g_voice_pos);
        advance(m, g_voice_start, g_voice_end, n * kVoiceCycles);
        if (g_voice_end > due + kAhead) due = g_voice_end - kAhead;
      } else {
        put32(r, 4, pos);
        due = m.now() + std::max(blocks, 1u) * kBlockCycles;
      }
      break;
    }
    default:
      return false;  // settings (gains, routing, filters): no answer needed
  }
  std::vector<u8> msg = {0x00, h[2], h[1], 0xF3, 0, 0, h[7], h[6]};
  msg.insert(msg.end(), r.begin(), r.end());
  if (g_c201) { const u32 n = static_cast<u32>(msg.size() - 6); msg[4] = static_cast<u8>(n); msg[5] = static_cast<u8>(n >> 8); }
  // With a single stream on the loudspeaker the mixer sleeps after a 35 until message 6A of the audio resource (0x0B) wakes it.
  std::vector<u8> then;
  if (q[1] == 0x34) then = {0x00, h[2], h[1], 0x0B, 0, 0, h[7], h[6], 0x00, 0x6A, 0x00, 0x00};
  isi_inject(m, std::move(msg), due, std::move(then));
  return false;  // the firmware frees the undeliverable message itself
}
}  // namespace

void set_audio_sink(AudioSink sink) { g_sink = std::move(sink); }

void set_camera_enabled(bool on) { g_cam_enabled = on; }
bool camera_active(const Raps2& m) { return g_cam_tick && m.now() - g_cam_tick < Raps2::kCpuHz / 2; }
u32 camera_captures() { return g_captures; }

void set_battery_c201(Raps2& m, int percent) {
  percent = std::clamp(percent, 0, 100);
  const int bars = percent >= 70 ? 4 : percent >= 45 ? 3 : percent >= 20 ? 2 : percent >= 8 ? 1 : 0;
  if (percent == g_percent) return;
  g_percent = percent;
  g_bars = bars;
  std::vector<u8> msg = {0x00, 0x00, 0x00, 0x17, 0x16, 0x00, 0x18, 0x3F, 0x00, 0x21, 0x00, 0x08, 0x00, 0x00,
                         0x00, 0x03, 0x16, 0x04, 0x04, static_cast<u8>(bars), 0x15, 0x04, 0x01, 0x00,
                         0x33, 0x04, static_cast<u8>(percent), 0x00};
  isi_inject(m, std::move(msg), m.now() + 30000, {});
}

void install_dsp_audio_c201(Raps2& m) {
  g_c201 = true;
  if (const char* e = std::getenv("TAURUS_SHM")) g_shm_base = static_cast<u32>(std::strtoul(e, nullptr, 0));
  install_isi_injector(m, 0xF05111A0, 0xF0589278);
  static const bool isilog = std::getenv("TAURUS_ISILOG") != nullptr;
  install_camera_c201(m);
  m.cpu.add_exec_hook(0xF0589278, [&m](Arm926& c) {
    if (isilog) {
      u8 h[64] = {};
      if (m.read_guest(c.reg(0), h, sizeof h)) {
        std::printf("ISI t=%.3f lr=%08x", static_cast<double>(m.now()) / static_cast<double>(Raps2::kCpuHz), c.reg(14));
        for (u8 v : h) std::printf(" %02x", v);
        std::printf("\n");
      }
    }
    {  // the camera app pressing "Capture" (resource 0x61, message 0x06 to the camera server)
      u8 q[12] = {};
      if (g_cam_enabled && m.read_guest(c.reg(0), q, sizeof q) && q[3] == 0x61 && q[9] == 0x06 && q[6] == 0x49) g_captures++;
    }
    if (g_bars >= 0) {  // the host's battery: rewrite the energy server's indications and replies (resource 0x17)
      u8 h[48] = {};
      if (m.read_guest(c.reg(0), h, sizeof h) && h[3] == 0x17) {
        const u32 end = std::min<u32>(6u + h[4] + 256u * h[5], sizeof h);
        for (u32 i = 10; i + 3 < end; ++i) {
          if (h[i] == 0x16 && h[i + 1] == 0x04) m.write_guest8(c.reg(0) + i + 3, static_cast<u8>(g_bars));
          if (h[i] == 0x33 && h[i + 1] == 0x04) m.write_guest8(c.reg(0) + i + 2, static_cast<u8>(g_percent));
        }
      }
    }
    return on_send(m, c);
  });
}

void install_dsp_audio(Raps2& m) {
  m.cpu.add_exec_hook(kDspValue, [&m](Arm926& c) { return on_dsp_value(m, c); });
  m.cpu.add_exec_hook(kIsiSend, [&m](Arm926& c) { return on_send(m, c); });
}

}  // namespace boot
}  // namespace taurus
