// HLE patches: places where we replace a firmware function by its result because the hardware it talks to
// (PEARL over CBUS, PLLs, ...) is not modelled, or because emulating it literally wastes time. Every patch
// states what the original code computes and why we skip it. Prefer real device models; keep this list short.
#include <algorithm>
#include <map>
#include "boot/hle_dsp.h"
#include "boot/hle_inject.h"
#include "boot/hle_patches.h"
#include "boot/xsr_format.h"

#include "common/env.h"
#include "common/log.h"
#include "machine/raps2.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace taurus {
static bool g_c201_hwoff = false;

namespace boot {

// PATCH: delay loops.
// The loaders busy-wait with `ldr r0,[clk_mhz]; muls r0,r3,r0; 1: subs r0,r0,#1; bhs 1b` (microsecond delays scaled
// by the MCU clock in MHz): up to 600 million instructions for the one second power-up waits. Nothing observable
// happens inside the loop, so we jump to its end: rN = 0xFFFFFFFF with flags N (bhs variant: loop runs rN+1 times)
// or rN = 0 with flags Z+C (bne variant: loop runs rN times). The cycle counter advances by the skipped
// iterations so that timers (once modelled) still see the elapsed time.
int accelerate_delay_loops(Raps2& m, u32 start, u32 end) {
  int n = 0;
  for (u32 a = start; a + 4 <= end; a += 2) {
    u16 op = m.bus.read16(a), br = m.bus.read16(a + 2);
    int reg = -1;
    if ((op & 0xF8FF) == 0x3801) reg = (op >> 8) & 7;                           // subs rN, #1
    else if ((op & 0xFFC0) == 0x1E40 && (op & 7) == ((op >> 3) & 7)) reg = op & 7;  // subs rN, rN, #1
    if (reg < 0) continue;
    bool bhs = br == 0xD2FD, bne = br == 0xD1FD;  // branch back to the subs
    if (!bhs && !bne) continue;
    m.cpu.add_exec_hook(a, [&m, reg, bhs](Arm926& c) {
      u32 v = c.reg(reg);
      u32 cps = c.cpsr() & ~(PSR_N | PSR_Z | PSR_C | PSR_V);
      u64 iters;
      if (bhs) {
        c.set_reg(reg, 0xFFFFFFFFu);
        cps |= PSR_N;
        iters = static_cast<u64>(v) + 1;
      } else {
        c.set_reg(reg, 0);
        cps |= PSR_Z | PSR_C;
        iters = v ? v : 0x100000000ull;
      }
      c.set_cpsr(cps);
      c.set_pc((c.pc() + 4) | 1);
      m.skip_cycles(iters * 2);
      return true;
    });
    ++n;
  }
  return n;
}

// PATCH: RAP3NAND flash access (BML_Open and the sector read wrapper).
// RAP3NAND reads the TOC and the images through Samsung's XSR BML (block management layer). BML_Open() needs the
// BML metadata that a flashed phone has in the OneNAND reservoir (blocks 1000..1023: "ULOCKPCH"/"LOCKPCHD"
// control pages, page logs with 0xFxFE markers, ...), which is not part of the firmware package, so the original
// code fails with "BML Open error: 801A0000" (see docs/boot.md, "XSR reservoir", and src/boot/xsr_format.cpp for
// how far a synthetic reservoir got). We replace:
//   BML_Open(vol)                 0x1001A362: return 0 (success).
//   read_sectors(dst, vsn, n)     0x1001056C: the loader's wrapper around BML_Read. The package layout is
//     identity mapped (virtual sector n = flash byte 512*n; the TOC "Nand address" values are flash offsets), so
//     copy n*512 bytes from the OneNAND model into guest memory and return 1 (success).
// Everything else (BML_Init, the OneNAND LLD probe) runs for real.
void install_loader_patches(Raps2& m) {
  const u32 kBmlOpen = 0x1001A362, kReadSectors = 0x1001056C;
  m.cpu.add_exec_hook(kBmlOpen, [](Arm926& c) {
    c.set_reg(0, 0);
    c.set_pc(c.reg(14));
    return true;
  });
  m.cpu.add_exec_hook(kReadSectors, [&m](Arm926& c) {
    u32 dst = c.reg(0), vsn = c.reg(1), n = c.reg(2);
    u64 off = static_cast<u64>(vsn) * 512, len = static_cast<u64>(n) * 512;
    if (off + len > OneNand::kTotalSize) {
      TLOG(log::Cat::boot, log::Level::Warn, "HLE read_sectors: vsn %u n %u beyond flash", vsn, n);
      c.set_reg(0, 0);
    } else {
      const u8* src = m.nand.main_data() + off;
      for (u64 i = 0; i < len; ++i) m.bus.write8(dst + static_cast<u32>(i), src[i]);
      c.set_reg(0, 1);
    }
    c.set_pc(c.reg(14));
    return true;
  });
  int n = accelerate_delay_loops(m, 0x10010400, 0x10010400 + 0x10600);
  TLOG(log::Cat::boot, log::Level::Info, "HLE: loader patches installed (%d delay loops in RAP3NAND)", n);
}


// PATCH (C: drive): the kernel's FAT layer reads/writes sectors through 0xF034092E (read) and 0xF03409E6 (write)
// with (r0 = drive id, r1 = first sector, r2 = count, r3 = buffer); both return 0 on success. Drive 3 is the user flash
// volume (C:, XSR partition 0x0A, STL on top of the OneNAND). A fresh flash has an empty STL, so the kernel would
// format it and the S40 UI finds none of its predef* files (variant_defaults.wbxml, ...). We serve drive 3 from a host
// FAT16 image built from the content image of the firmware package (tools/cnt_image.py), kept in host memory;
// machine/state.cpp writes the changes to the phone memory directory. Without the image file the real path runs.
CDrive& cdrive() {
  static CDrive d;
  static bool tried = false;
  if (tried) return d;
  tried = true;
  std::vector<std::string> cands;
  if (const char* e = std::getenv("TAURUS_CDRIVE")) cands.push_back(e);
  // TAURUS_LITEC=1: the image without the preinstalled Java suites (tools/cdrive_lite.py): shorter first boot, no games and apps.
  if (std::getenv("TAURUS_LITEC")) {
    cands.push_back("firmware/rm540_11.00/c_drive_lite.img");
    cands.push_back("../firmware/rm540_11.00/c_drive_lite.img");
  }
  cands.push_back("firmware/rm540_11.00/c_drive.img");
  cands.push_back("../firmware/rm540_11.00/c_drive.img");
  for (const std::string& c : cands)
    if (std::FILE* f = std::fopen(c.c_str(), "rb")) {
      std::fseek(f, 0, SEEK_END);
      long n = std::ftell(f);
      std::fseek(f, 0, SEEK_SET);
      d.img.resize(static_cast<size_t>(n));
      if (std::fread(d.img.data(), 1, d.img.size(), f) != d.img.size()) d.img.clear();
      std::fclose(f);
      if (!d.img.empty()) { TLOG(log::Cat::boot, log::Level::Info, "HLE: C: drive image %s (%zu bytes)", c.c_str(), d.img.size()); break; }
    }
  d.dirty.assign((d.img.size() + CDrive::kChunk - 1) / CDrive::kChunk, 0);
  return d;
}

static const u32 kCDrive = std::getenv("TAURUS_CDRIVEID") ? static_cast<u32>(std::strtoul(std::getenv("TAURUS_CDRIVEID"), nullptr, 0)) : 0;

static void install_cdrive_hle(Raps2& m) {
  if (std::getenv("TAURUS_NOCDRIVE") || cdrive().img.empty()) return;
  // open(drive) 0xF0340884: mark the drive as mounted with the geometry of an XSR volume (entry layout as filled by
  // 0xF03408C6..EC: +0 u32 bytes/sector, +4/+6/+8/+0xA u16 sector/page counts, +0xC drive id, +0xD mounted flag).
  m.cpu.add_exec_hook(0xF0340884, [&m](Arm926& c) {
    if (c.reg(0) != kCDrive) return false;
    const u32 tbl = 0xD967AADC;
    for (u32 i = 0; i < 7; ++i) {
      u32 e = tbl + i * 16;
      u8 id = 0;
      m.read_guest(e + 0xC, &id, 1);
      if (id != kCDrive) continue;
      const u32 geo[3] = {512, 0x00040004, 0x00400040};
      for (u32 k = 0; k < 12; ++k) m.write_guest8(e + k, static_cast<u8>(geo[k / 4] >> ((k % 4) * 8)));
      m.write_guest8(e + 0xD, 1);
    }
    c.set_reg(0, 0);
    c.set_pc(c.reg(14));
    return true;
  });
  // drive info 0xF0340B54(drive, out): out[0] = capacity in sectors = XSR partition geometry * percentage. Partition 8
  // (C:) does not exist in our synthetic XSR table, so the capacity is 0 and the mount check 0xF01F90E2..1A rejects the
  // volume (0x3C) and formats it. Report the size of the host image (plus the MBR gap) instead.
  m.cpu.add_exec_hook(0xF0340BA2, [&m](Arm926& c) {
    u8 id = 0;
    m.read_guest(0xD967AADCu + c.reg(5) * 16 + 0xC, &id, 1);
    if (id == kCDrive) c.set_reg(0, static_cast<u32>(cdrive().img.size() / 512) + 0x100);
    return false;
  });
  for (int wr = 0; wr < 2; ++wr)
    m.cpu.add_exec_hook(wr ? 0xF03409E6u : 0xF034092Eu, [&m, wr](Arm926& c) {
      if (c.reg(0) != kCDrive) return false;
      std::vector<u8>& img = cdrive().img;
      // The kernel expects an MBR in sector 0 (0xF01F8F46: partition type at +0x1C2 must pass 0xF01F5D32) and the FAT16
      // boot sector at the partition start; the content image is the bare volume, so we put it behind a synthetic MBR.
      const u32 kStart = 0x80;
      u32 lsn = c.reg(1), n = c.reg(2), buf = c.reg(3);
      static const bool cdlog = std::getenv("TAURUS_CDLOG") != nullptr;
      if (cdlog) std::printf("CDRIVE %s lsn=%u n=%u buf=%08x i=%llu\n", wr ? "write" : "read", lsn, n, buf, static_cast<unsigned long long>(c.instr_count()));
      u64 vol_secs = img.size() / 512;
      if (static_cast<u64>(lsn) + n > kStart + vol_secs) { c.set_reg(0, 1); c.set_pc(c.reg(14)); return true; }
      for (u32 k = 0; k < n; ++k) {
        u32 sec = lsn + k;
        u8 tmp[512] = {};
        const u8* p = tmp;
        if (sec == 0) {
          tmp[0x1BE] = 0x80; tmp[0x1BF] = 0xFE; tmp[0x1C0] = 0xFF; tmp[0x1C1] = 0xFF; tmp[0x1C2] = 0x06;
          tmp[0x1C3] = 0xFE; tmp[0x1C4] = 0xFF; tmp[0x1C5] = 0xFF;
          u32 st = kStart, sz = static_cast<u32>(vol_secs);
          for (int b = 0; b < 4; ++b) { tmp[0x1C6 + b] = static_cast<u8>(st >> (8 * b)); tmp[0x1CA + b] = static_cast<u8>(sz >> (8 * b)); }
          tmp[0x1FE] = 0x55; tmp[0x1FF] = 0xAA;
        } else if (sec >= kStart) {
          p = &img[static_cast<size_t>(sec - kStart) * 512];
        }
        if (wr) {
          if (sec >= kStart) {
            const size_t off = static_cast<size_t>(sec - kStart) * 512;
            m.read_guest(buf + k * 512, &img[off], 512);
            cdrive().mark(off, 512);
          }
        } else {
          m.write_guest(buf + k * 512, p, 512);
        }
      }
      c.set_reg(0, 0);
      c.set_pc(c.reg(14));
      return true;
    });
}

// C2-01 experiments: TAURUS_RET="pc[=r0],..." return from the function; TAURUS_TR="pc:reg,..." print the string in reg;
// TAURUS_SETR="pc:reg=val,..." set a register; TAURUS_POKE="pc:reg+off=byte,..." write a guest byte.
static void install_env_patches(Raps2& m) {
  auto each = [](const char* name, auto f) {
    const char* e = std::getenv(name);
    while (e && *e) { char* end = nullptr; const u32 pc = static_cast<u32>(std::strtoul(e, &end, 16)); f(pc, end); e = std::strchr(end, ','); if (e) ++e; }
  };
  // TAURUS_CALLS=file of hex pcs: print every one executed between f057f4ac and f057f508 (once per run).
  if (const char* f = std::getenv("TAURUS_CALLS")) {
    static int on = 0;
    m.cpu.add_exec_hook(0xF057F4AC, [](Arm926&) { if (!on) on = 1; return false; });
    m.cpu.add_exec_hook(0xF057F508, [](Arm926& c) { if (on == 1) { std::printf("CALLS end r0=%x\n", c.reg(0)); on = 2; } return false; });
    if (std::FILE* h = std::fopen(f, "r")) {
      unsigned pc = 0;
      while (std::fscanf(h, "%x", &pc) == 1)
        m.cpu.add_exec_hook(pc, [pc](Arm926& c) { if (on == 1) std::printf("CALL %08x r0=%x r1=%x r2=%x lr=%08x\n", pc, c.reg(0), c.reg(1), c.reg(2), c.reg(14)); return false; });
      std::fclose(h);
    }
  }
  // TAURUS_TASK=hex: log OS messages sent by/to that task and what it receives (C2-01 addresses).
  if (const char* t = std::getenv("TAURUS_TASK")) {
    static u8 want = 0; want = static_cast<u8>(std::strtoul(t, nullptr, 16));
    static auto dump = [](Raps2& mm, const char* tag, u8 task, u32 dest, u32 msg) {
      static FILE* f = std::fopen("tk.log", "w"); if (!f) return;  // own file: emulator logs cut lines on stdout
      u8 d[20] = {0}; if (msg > 0x1000) mm.read_guest(msg, d, 20);
      std::fprintf(f, "TK %s t=%02x d=%x i=%llu ", tag, task, dest, static_cast<unsigned long long>(mm.cpu.instr_count()));
      if (std::getenv("TAURUS_HWUNTIL") && task == 0x1f && d[3] == 0x10 && d[9] == 0x83) g_c201_hwoff = true;  // UI acked phase 0x82
      for (u8 v : d) std::fprintf(f, "%02x", v);
      std::fprintf(f, "\n"); std::fflush(f);
    };
    m.cpu.add_exec_hook(0xF0504C5E, [&m](Arm926& c) { u8 cur = 0; m.read_guest(0xD9C43F06, &cur, 1);
      if (std::getenv("TAURUS_STK") && cur == (std::getenv("TAURUS_STK32") ? 0x32 : 0x1f) && (std::getenv("TAURUS_STK32") || c.reg(0) == 0x3e) && c.reg(1) > 0x1000) {
        u8 h[10] = {0}; m.read_guest(c.reg(1), h, 10);
        if (std::getenv("TAURUS_STK32") ? (h[3] == 0x15) : (h[3] == 0x10 && (h[9] == 0x83 || h[9] == 0x81))) {
          std::printf("STK id=%02x tr=%02x lr=%08x:", h[9], h[8], c.reg(14));
          for (u32 i = 0; i < 160; ++i) { const u32 w = m.read_guest32(c.reg(13) + 4 * i); if ((w & 1) && w >= 0xF0100000 && w < 0xF3800000) std::printf(" %x", w); }
          std::printf("\n");
        }
      } if (want == 0xFF || cur == want || c.reg(0) == want) dump(m, "snd", cur, c.reg(0), c.reg(1)); return false; });
    static u32 ret = 0; static bool inside = false;
    m.cpu.add_exec_hook(0xF0505744, [&m](Arm926& c) { u8 cur = 0; m.read_guest(0xD9C43F06, &cur, 1); if (cur == want) { std::printf("TK wait t=%02x lr=%08x\n", cur, c.reg(14)); } return false; });
  }
  // TAURUS_LOGPC="pc,...": log each execution (instr, r0, r1, lr, current task), first 40 per pc.
  each("TAURUS_LOGPC", [&m](u32 pc, const char*) {
    m.cpu.add_exec_hook(pc, [&m, pc, n = 0](Arm926& c) mutable {
      if (++n <= (std::getenv("TAURUS_LOGN") ? std::atoi(std::getenv("TAURUS_LOGN")) : 40)) std::printf("PC %08x i=%llu r0=%x r1=%x lr=%08x t=%02x [r0]=%08x\n", pc, static_cast<unsigned long long>(c.instr_count()), c.reg(0), c.reg(1), c.reg(14), m.read_guest32(0xD9C43F04) >> 16 & 0xff, c.reg(0) > 0x1000 ? m.read_guest32(c.reg(0) & ~3u) : 0);
      if (std::getenv("TAURUS_LOGSTR")) { for (int rn : {0, 1, 4}) { std::string s; u32 a = c.reg(rn); for (int k = 0; a > 0x1000 && k < 80; ++k) { u8 b[2] = {0, 0}; m.read_guest(a + 2 * k, b, 2); if (!b[0] || b[1] || b[0] < 32) break; s += static_cast<char>(b[0]); } if (s.size() > 1) std::printf("  STR r%d=%s\n", rn, s.c_str()); } }
      if (std::getenv("TAURUS_LOGSTK")) { std::printf("  STK r2=%x r3=%x:", c.reg(2), c.reg(3)); const u32 sp = c.reg(13); for (int k = 0, n = 0; k < 500 && n < 60; ++k) { const u32 v = m.read_guest32(sp + 4 * k); if ((v & 1) && v > 0xF0100000 && v < 0xF4000000) { std::printf(" %08x", v); ++n; } } std::printf("\n"); }
      return false; });
  });
  // Diagnostic only: UI startup component reports "done" as soon as its state probe says 1/3.
  if (std::getenv("TAURUS_UIDONE"))
    m.cpu.add_exec_hook(0xF33CED04, [](Arm926& c) { std::printf("UIDONE forced\n"); c.set_reg(4, c.reg(5)); c.set_reg(5, 0); c.set_pc(0xF33CECAD); return true; });
  // Experiment: after the MTC server answers the UI's 0x78 query, feed it its internal "event 7" so that it
  // emits the state indication (0xC0, state 0, action 3) through its own code.
  if (std::getenv("TAURUS_MTCIND")) {
    static int step = 0;
    m.cpu.add_exec_hook(0xF057EE70, [](Arm926& c) { if (step == 0 && c.reg(0) == 0x79) step = 1; return false; });
    m.cpu.add_exec_hook(0xF057FB6C, [&m](Arm926& c) {
      static u32 old = 0;
      if (step == 2) { step = 3; m.write_guest8(0xD9C428E8 + 0x24, old & 0xFF); m.write_guest8(0xD9C428E8 + 0x25, (old >> 8) & 0xFF); m.write_guest8(0xD9C428E8 + 0x26, (old >> 16) & 0xFF); m.write_guest8(0xD9C428E8 + 0x27, old >> 24); return false; }
      if (step != 1) return false;
      step = 2;
      old = m.read_guest32(0xD9C428E8 + 0x24);
      const u32 p = (c.reg(13) - 0x400) & ~3u;  // scratch below the stack: the event is only read
      for (u32 i = 0; i < 4; ++i) m.write_guest8(0xD9C428E8 + 0x24 + i, (p >> (8 * i)) & 0xFF);
      std::printf("MTCIND inject i=%llu\n", static_cast<unsigned long long>(c.instr_count()));
      m.write_guest8(p + 2, 7); m.write_guest8(p + 3, 0);
      c.set_reg(14, 0xF057FB6D); c.set_pc(0xF057F765); return true; });
  }
  // Experiment: the faked GPU completion never releases the surface write lock; drop it so the frame can be shown.
  if (std::getenv("TAURUS_UNLOCK"))
    m.cpu.add_exec_hook(0xF03A5BD0, [&m](Arm926& c) {
      const u32 s = c.reg(4);
      if (m.read_guest32(s + 0x34) & 0xFFFF) { m.write_guest8(s + 0x34, 0); m.write_guest8(s + 0x35, 0); std::printf("UNLOCK surf=%08x i=%llu\n", s, static_cast<unsigned long long>(c.instr_count())); }
      return false; });
  // Experiment: log the status of the UI startup query (code 0x484F) and report success instead of failure.
  if (std::getenv("TAURUS_UIQOK"))
    m.cpu.add_exec_hook(0xF33CEC18, [&m](Arm926& c) {
      const u32 p = c.reg(4);
      std::printf("UIQ event=%u data=%08x %08x\n", c.reg(1), m.read_guest32(p & ~3u), m.read_guest32((p & ~3u) + 4));
      if (c.reg(1) == 5) c.set_reg(1, 4);
      return false; });
  each("TAURUS_RET", [&m](u32 pc, const char* r) {
    const bool has = *r == '='; const u32 v = has ? static_cast<u32>(std::strtoul(r + 1, nullptr, 0)) : 0;
    m.cpu.add_exec_hook(pc, [has, v](Arm926& c) { if (has) c.set_reg(0, v); c.set_pc(c.reg(14)); return true; });
  });
  each("TAURUS_TR", [&m](u32 pc, const char* r) {
    const int reg = std::atoi(r + 1);
    m.cpu.add_exec_hook(pc, [&m, reg, pc](Arm926& c) { std::printf("TR %08x lr=%08x r0=%x r1=%x r2=%x %s\n", pc, c.reg(14), c.reg(0), c.reg(1), c.reg(2), m.read_guest_cstr(c.reg(reg)).c_str()); return false; });
  });
  each("TAURUS_SETR", [&m](u32 pc, const char* r) {
    char* q = nullptr; const int reg = static_cast<int>(std::strtol(r + 1, &q, 10)); const u32 v = static_cast<u32>(std::strtoul(q + 1, nullptr, 0));
    m.cpu.add_exec_hook(pc, [reg, v](Arm926& c) { c.set_reg(reg, v); return false; });
  });
  each("TAURUS_POKE", [&m](u32 pc, const char* r) {
    char* q = nullptr; const int reg = static_cast<int>(std::strtol(r + 1, &q, 10)); const u32 off = static_cast<u32>(std::strtoul(q + 1, &q, 0)); const u32 v = static_cast<u32>(std::strtoul(q + 1, nullptr, 0));
    m.cpu.add_exec_hook(pc, [&m, reg, off, v](Arm926& c) { m.write_guest8(c.reg(reg) + off, static_cast<u8>(v)); return false; });
  });
}

// C2-01 (RM-721 v11.40) patches, the counterparts of the X3-00 ones below.
// PATCH (C2-01 C: drive): same idea as install_cdrive_hle with the RM-721 v11.40 addresses. Drive table 0xD9688ABC (4 x 16
// bytes, +0xC drive id, +0xD mounted); C: is drive 0 (XSR partition 0, absent from our synthetic XSR table).
// open = 0xF0212048, size query = 0xF0212318, read = 0xF02120F2, write = 0xF02121AA, discard = 0xF0212280.
static void install_c201_cdrive(Raps2& m) {
  if (std::getenv("TAURUS_NOCDRIVE") || cdrive().img.empty()) return;
  const u32 tbl = 0xD9688ABC;
  // open: return value of the flash layer (0xF021208A) -> success; then fill the geometry before returning (0xF02120B2).
  m.cpu.add_exec_hook(0xF021208A, [&m, tbl](Arm926& c) {
    u8 id = 0xFF; m.read_guest(c.reg(4) + 0xC, &id, 1);
    if (id == 0) c.set_reg(0, 0);
    return false;
  });
  m.cpu.add_exec_hook(0xF02120B2, [&m, tbl](Arm926& c) {
    u8 id = 0xFF; m.read_guest(c.reg(4) + 0xC, &id, 1);
    if (id != 0 || c.reg(4) < tbl || c.reg(4) >= tbl + 64) return false;
    const u32 geo[3] = {512, 0x00040004, 0x00400040};
    for (u32 k = 0; k < 12; ++k) m.write_guest8(c.reg(4) + k, static_cast<u8>(geo[k / 4] >> ((k % 4) * 8)));
    m.write_guest8(c.reg(4) + 0xD, 1);
    c.set_reg(5, 0);
    std::printf("CDRIVE C: mounted\n");
    return false;
  });
  m.cpu.add_exec_hook(0xF0212366, [&m, tbl](Arm926& c) {
    u8 id = 0xFF; m.read_guest(tbl + c.reg(5) * 16 + 0xC, &id, 1);
    if (id == 0) c.set_reg(0, static_cast<u32>(cdrive().img.size() / 512) + 0x100);
    return false;
  });
  m.cpu.add_exec_hook(0xF0212280, [](Arm926& c) {
    if (c.reg(0) != 0) return false;
    c.set_reg(0, 0); c.set_pc(c.reg(14) | 1); return true;
  });
  for (int wr = 0; wr < 2; ++wr)
    m.cpu.add_exec_hook(wr ? 0xF02121AAu : 0xF02120F2u, [&m, wr](Arm926& c) {
      if (c.reg(0) != 0) return false;
      std::vector<u8>& img = cdrive().img;
      const u32 kStart = 0x80, lsn = c.reg(1), n = c.reg(2), buf = c.reg(3);
      static const bool cdlog = std::getenv("TAURUS_CDLOG") != nullptr;
      if (cdlog) std::printf("CDRIVE %s lsn=%u n=%u buf=%08x\n", wr ? "write" : "read", lsn, n, buf);
      const u64 vol = img.size() / 512;
      u32 rc = 0;
      if (static_cast<u64>(lsn) + n > kStart + vol) rc = 1;
      for (u32 k = 0; !rc && k < n; ++k) {
        const u32 sec = lsn + k;
        u8 tmp[512] = {};
        if (sec == 0) {
          tmp[0x1BE] = 0x80; tmp[0x1BF] = 0xFE; tmp[0x1C0] = 0xFF; tmp[0x1C1] = 0xFF; tmp[0x1C2] = 0x06;
          tmp[0x1C3] = 0xFE; tmp[0x1C4] = 0xFF; tmp[0x1C5] = 0xFF;
          for (int b = 0; b < 4; ++b) { tmp[0x1C6 + b] = static_cast<u8>(kStart >> (8 * b)); tmp[0x1CA + b] = static_cast<u8>(static_cast<u32>(vol) >> (8 * b)); }
          tmp[0x1FE] = 0x55; tmp[0x1FF] = 0xAA;
        }
        if (wr) { if (sec >= kStart) { m.read_guest(buf + k * 512, &img[static_cast<size_t>(sec - kStart) * 512], 512); cdrive().mark(static_cast<size_t>(sec - kStart) * 512, 512); } }
        else m.write_guest(buf + k * 512, sec >= kStart ? &img[static_cast<size_t>(sec - kStart) * 512] : tmp, 512);
      }
      c.set_reg(0, rc);
      c.set_pc(c.reg(14) | 1);
      return true;
    });
}

static void install_c201_patches(Raps2& m) {
  // Without the DSP stand-in (TAURUS_NOAUDIO) a Java MIDI player never completes and the game hangs. Rename the MIDI types in the firmware's MIME
  // table so Manager.createPlayer throws MediaException, which games catch. 
  if (std::getenv("TAURUS_NOAUDIO")) {
    static const char kMidi[] = "audio/mid\0\0audio/midi\0\0audio/x-mid\0\0audio/x-midi";
    u8* d = m.nand.main_data();
    u8* end = d + OneNand::kTotalSize;
    u8* at = std::search(d, end, kMidi, kMidi + sizeof kMidi - 1);
    if (at != end)
      for (size_t i = 0; i + 1 < sizeof kMidi; ++i)
        if (at[i] == 'm' && at[i + 1] == 'i') at[i] = 'z';
  }
  if (!std::getenv("TAURUS_NOAUDIO")) install_dsp_audio_c201(m);
  // Task 0x3C gets a periodic signal (0xC0..0x21D range, seen 0x1F8) that starts a shutdown countdown: it masks TIMER0
  // (killing every kernel message timer, so UI timeouts and Java sleeps never expire). Cause is missing hardware: ignore it.
  m.cpu.add_exec_hook(0xF05860EE, [](Arm926& c) {
    if (TAURUS_ENV("TAURUS_KEEPSHUT")) return false;
    std::printf("C201 shutdown signal %x ignored\n", c.reg(4)); c.set_pc(0xF05860DAu | 1); return true; });
  if (const char* e = std::getenv("TAURUS_MSGLOG")) {
    const unsigned long long from = std::strtoull(e, nullptr, 0);
    for (u32 pc : {0xF0505744u, 0xF0505C64u, 0xF0505E16u})
      m.cpu.add_exec_hook(pc, [&m, from, pc](Arm926& c) {
        if (c.instr_count() < from) return false;
        u8 t = 0; m.read_guest(0xD9C43F06, &t, 1);
        static const u8 want = std::getenv("TAURUS_UITASK") ? static_cast<u8>(std::strtoul(std::getenv("TAURUS_UITASK"), nullptr, 16)) : 0x1f; if (t != want) return false;
        std::printf("UI i=%llu %s r0=%08x lr=%08x\n", static_cast<unsigned long long>(c.instr_count()), pc == 0xF0505744u ? "recv" : pc == 0xF0505C64u ? "obtain" : "release", c.reg(0), c.reg(14));
        return false;
      });
    m.cpu.add_exec_hook(0xF0504C5E, [&m, from](Arm926& c) {
      if (c.instr_count() < from) return false;
      u8 b[16] = {}; u8 t = 0; m.read_guest(c.reg(1), b, sizeof b); m.read_guest(0xD9C43F06, &t, 1);
      std::printf("MSG i=%llu %02x>%02x lr=%08x ", static_cast<unsigned long long>(c.instr_count()), t, c.reg(0), c.reg(14));
      for (u8 v : b) std::printf("%02x", v);
      std::printf("\n"); return false;
    });
  }
  // AOPCAPPL init (0xF07F9514) asserts when a 16-byte product item cannot be read from the (empty) permanent memory.
  m.cpu.add_exec_hook(0xF07F9518, [&m](Arm926& c) {
    if (c.reg(0) >= 0x10) return false;
    std::printf("C201 aopc item missing, using zeros\n");
    for (int k = 0; k < 16; k += 4) m.bus.write32(c.reg(13) + 8 + k, 0);
    c.set_pc(0xF07F9530u | 1); return true;
  });
  static bool fake = false;
  // start-up reason: the power key was pressed
  m.cpu.add_exec_hook(0x08001D32, [](Arm926& c) { c.set_reg(4, c.reg(4) | 1); return false; });
  // self tests that need PEARL loops: pass
  for (u32 t : {0xF05A9AACu, 0xF05A9FC2u, 0xF05AAF3Au})
    m.cpu.add_exec_hook(t, [&m](Arm926& c) { m.write_guest8(c.reg(0), 0); c.set_pc(c.reg(14)); return true; });
  // deep sleep (SRAM standby routine entering the boot ROM): run the plain WFI routine
  m.cpu.add_exec_hook(0x08003800, [](Arm926& c) { c.set_pc(0xF0952000u); return true; });
  // messages for the absent modem (device 0x7C): accepted and dropped by the link layer (X3: router table byte)
  m.cpu.add_exec_hook(0xF0588F80, [&m](Arm926& c) {
    u8 h[4] = {0}; m.read_guest(c.reg(0), h, 4);
    static int n = 0;
    if (h[1] != 0x7C) return false;
    if (n++ < 40) { u8 d[20] = {0}, cur = 0; m.read_guest(c.reg(0), d, 20); m.read_guest(0xD9C43F06, &cur, 1); std::printf("C201 to-modem res=%02x t=%02x lr=%08x ", h[3], cur, c.reg(14)); for (u8 v : d) std::printf("%02x", v); std::printf("\n"); }
    if (const char* e = std::getenv("TAURUS_REPLY")) {
      u8 d[12] = {0}; m.read_guest(c.reg(0), d, 12);
      while (e && *e) {
        unsigned r = 0, q = 0, a = 0;
        if (std::sscanf(e, "%x:%x:%x", &r, &q, &a) == 3 && d[3] == r && d[9] == q) {
          m.write_guest8(c.reg(0) + 1, d[2]); m.write_guest8(c.reg(0) + 2, 0x7C); m.write_guest8(c.reg(0) + 6, d[7]); m.write_guest8(c.reg(0) + 7, d[6]); m.write_guest8(c.reg(0) + 9, static_cast<u8>(a));
          std::printf("C201 modem replies res=%02x msg=%02x\n", r, a); c.set_pc(0xF0589278u | 1); return true;
        }
        e = std::strchr(e, ','); if (e) ++e;
      }
    }
    if (std::getenv("TAURUS_ROUTE7C")) return false;  // let the firmware router send it
    c.set_reg(0, 0); c.set_pc(c.reg(14)); return true;
  });
  // C2-01: task 0x1f spins until a hardware "ready" word (0xffd23000+0x7c0) is non-zero; that block is not modelled
  m.cpu.add_exec_hook(0xF03B35E4, [](Arm926& c) { c.set_reg(0, 1); return false; });
  // C2-01: security server state (ctx+0x81, init 2 and only updated by the SIM side): 0 = no code needed, no SIM
  m.cpu.add_exec_hook(0xF05260A8, [&m](Arm926& c) { if (!std::getenv("TAURUS_NOSEC")) m.write_guest8(c.reg(4) + 0x81, 0); return false; });
  // C2-01: completion wait of the unmodelled hardware engine at 0xffd23000 (driver f03b46c6): report it done at once
  m.cpu.add_exec_hook(0xF03B477E, [&m](Arm926& c) {
    u8 ch = 0; m.read_guest(c.reg(13) + 0xC, &ch, 1); { static int k = 0; if (std::getenv("TAURUS_CHLOG") && k++ < 12) std::printf("C201 wait ch@sp=%u sem=%u flag=%u i=%llu\n", ch, c.reg(0), c.reg(6), static_cast<unsigned long long>(c.instr_count())); }
    if (const char* l = std::getenv("TAURUS_HWCH")) {  // only complete these channels ("1,25"); the others block as on the real code
      bool ok = false; while (l && *l) { if (std::strtoul(l, nullptr, 10) == ch) ok = true; l = std::strchr(l, ','); if (l) ++l; }
      if (!ok) return false;
    }
    if (g_c201_hwoff) return false;
    static int done = 0; if (const char* mx = std::getenv("TAURUS_HWMAX")) if (done++ >= std::atoi(mx)) return false;
    if (std::getenv("TAURUS_HWDELAY") && c.reg(6)) { m.write_guest8(c.reg(5) + 0xC, 1); return false; }  // block for real; the shortened timer completes it
    static int n = 0; if (n++ < 20) std::printf("C201 hwwait done sem=%u\n", c.reg(0));
    if (std::getenv("TAURUS_HWERR") && c.reg(6)) { for (int i = 0; i < 4; ++i) m.write_guest8(c.reg(13) + 4 + i, i ? 0xFF : 0xF6); c.set_pc(0xF03B4782u | 1); return true; }  // report time-out (result -10)
    m.write_guest8(c.reg(5) + 0xC, 1); c.set_pc(0xF03B4782u | 1); return true;
  });
  m.cpu.add_exec_hook(0xF03B46C6, [&m](Arm926& c) {
    static std::map<u64, int> seen; u8 t = 0; m.read_guest(0xD9C43F06, &t, 1);
    u64 k = (u64(c.reg(14)) << 16) | (t << 8) | (c.reg(0) & 0xFF); int n = ++seen[k];
    if (n == 1 || n == 100 || n == 10000) { std::printf("C201 hwop ch=%u to=%d t=%02x lr=%08x n=%d\n", c.reg(0), int(c.reg(1)), t, c.reg(14), n); if (n == 100) { std::printf("HWSTK %u", c.reg(0)); for (u32 i = 0; i < 60; ++i) { u32 v = m.read_guest32(c.reg(13) + 4 * i); if ((v & 1) && (v >> 24) >= 0xF0 && (v >> 24) <= 0xF3) std::printf(" %08x", v); } std::printf("\n"); } }
    return false; });
  // shorten the driver's own time-out timer so it acts as the completion interrupt (TAURUS_HWDELAY = timer units)
  m.cpu.add_exec_hook(0xF03B476A, [](Arm926& c) { if (const char* e = std::getenv("TAURUS_HWDELAY")) c.set_reg(2, std::strtoul(e, nullptr, 0)); return false; });
  // give untimed waits a timer too (same single timer slot as the driver: skipped while it is in use)
  m.cpu.add_exec_hook(0xF03B46FA, [&m](Arm926& c) {
    if (std::getenv("TAURUS_HWDELAY") && std::getenv("TAURUS_HWALL") && !m.read_guest32(0xD977A2B4)) c.set_reg(6, 1);
    return false; });
  m.cpu.add_exec_hook(0xF03C5D50, [&m](Arm926& c) {  // TAURUS_HWLOG: data words written to the 0xffd23000 engine
    static FILE* f = std::getenv("TAURUS_HWLOG") ? std::fopen("hw.log", "w") : nullptr; static int n = 0; u8 t = 0; m.read_guest(0xD9C43F06, &t, 1);
    if (f && n++ < 200000) std::fprintf(f, "%02x %x %08x %08x\n", t, c.reg(0), c.reg(1), c.reg(14));
    return false; });
  // kgsl waitirq: the GPU thread reads an interrupt count that nobody writes (garbage -> endless loop); give it a real one
  m.cpu.add_exec_hook(0xF03B4A6A, [](Arm926& c) { const char* e = std::getenv("TAURUS_IRQCNT"); if (e) c.set_reg(0, std::strtoul(e, nullptr, 0)); return false; });
  // GPU "drawing pending" flag: the ch4 interrupt handler would clear it; do that when our fake wait returns
  m.cpu.add_exec_hook(0xF03B48EE, [&m](Arm926& c) { if (std::getenv("TAURUS_GPUDONE")) m.write_guest8(c.reg(4) + 0x1F, 0); return false; });
  m.cpu.add_exec_hook(0xF03B48D0, [&m](Arm926& c) { if (std::getenv("TAURUS_GPUDONE")) m.write_guest8(m.read_guest32(c.reg(6) + 0x30) + c.reg(4) - 1, 0); return false; });
  // C2-01 ISI route table (X3: 0xD9C3E9CA+0x1F): mark device 0x7C reachable
  m.cpu.add_exec_hook(0xF05896BE, [&m](Arm926&) { if (std::getenv("TAURUS_ROUTE7C")) m.write_guest8(0xD9C5033Eu + 0x1F, 1); return false; });
  // MTC phase wait: the modem-side member (ComMgr) never reports ready; complete the phase when only one is missing
  m.cpu.add_exec_hook(0xF0590A7E, [&m](Arm926& c) {
    if (!std::getenv("TAURUS_FORCE1")) return false;
    const u32 r5 = c.reg(5); const u32 p = m.read_guest32(r5 + 0x10); u8 n = 0; m.read_guest(p + 8, &n, 1);
    u32 got = 0; for (u32 i = 0; i < n; ++i) { u8 v = 0; m.read_guest(r5 + 0x14 + i, &v, 1); got += v == 2; }
    if (n > 1 && got + 1 >= n) { for (u32 i = 0; i < n; ++i) m.write_guest8(r5 + 0x14 + i, 2); std::printf("C201 phase forced n=%u\n", n); }
    return false;
  });
  // software watchdog tick and the modem "send" check
  m.cpu.add_exec_hook(0xF0586A78, [](Arm926& c) { c.set_pc(c.reg(14)); return true; });
  m.cpu.add_exec_hook(0xF057F508, [](Arm926& c) { c.set_reg(0, 0); return false; });
  // power-registry delete (X3 0xF0286850)
  m.cpu.add_exec_hook(0xF02AE9F4, [](Arm926& c) { c.set_pc(c.reg(14)); return true; });
  // modem "did not come up" time-out: play its "alive" message instead (X3 0xF05DAFCC)
  m.cpu.add_exec_hook(0xF0580218, [&m](Arm926& c) {
    u8 st = 0; m.read_guest(0xD9C428E8 + 0x12, &st, 1);
    std::printf("C201 timeout state=%u\n", st);
    if (st != 2) { c.set_pc(c.reg(14)); return true; }
    fake = true; c.set_pc(0xF057F3D4u | 1); return true;
  });
  m.cpu.add_exec_hook(0xF057F3E0, [](Arm926& c) { if (fake) { fake = false; c.set_reg(1, 0xF0A5ACD0u); std::printf("C201 modem alive (faked)\n"); } return false; });
}

void install_hle_patches(Raps2& m) {
  synthesize_xsr_metadata(m.nand);
  if (std::getenv("TAURUS_NOX3")) { accelerate_delay_loops(m, 0x08001000, 0x08002E00); install_env_patches(m); install_c201_patches(m); install_c201_cdrive(m); return; }
  install_cdrive_hle(m);
  // PATCH (temporary): kernel 0xF0286850 deletes the power-registry entry (0x4E, 0x80) that the module init message
  // (0xC012 -> 0xF027C9FF -> 0xF027D974) would have created; our boot reaches the power-on request first and the
  // delete asserts (hw_reset_generate(13)). Skip the delete.
  m.cpu.add_exec_hook(0xF0286850, [](Arm926& c) {
    c.set_pc(c.reg(14));
    return true;
  });
  // PATCH (start-up reason): ADA 0x08001C02 builds the start-up reason word from PEARL/GPIO state (bit 2 = 0x4 and 0x4000 here).
  // The kernel (0xF06B9C74, "MTC_Prod_MandatoryInit: PWR key startup: Show BootLogo") only takes the power-key start-up path
  // when bit 0 is set, which nothing in ADA ever sets: we press the power key.
  m.cpu.add_exec_hook(0x08001D32, [](Arm926& c) {
    c.set_reg(4, c.reg(4) | 1);
    return false;
  });
  // PATCH (modem out of scope): 0xF05DAFCC is the power module's "device did not come up in time" timeout (state byte
  // [0xD9C31DC8+0x12] == 2 = waiting, mask byte +0x13 = devices still missing; table 0xF080FACE lists them: just 0x7C = the
  // cellular modem/DSP). Without it the timeout ends in hw_reset_generate(0x18) via 0xF06B9C4C. Instead of waiting for the
  // modem's "alive" message we play it: jump into the message handler 0xF05DA228 (which clears the device's mask bit, and
  // when the mask is empty moves the power state machine on: state 1, message 0xDC ...) pretending the message came from
  // device 0x7C (hook at 0xF05DA234 supplies the sender byte), and mark the device present in the router table 0xD9C3E9CA.
  auto fake_modem = std::make_shared<bool>(false);
  m.cpu.add_exec_hook(0xF05DAFCC, [&m, fake_modem](Arm926& c) {
    u8 st = 0;
    m.read_guest(0xD9C31DC8u + 0x12, &st, 1);
    if (st != 2 || TAURUS_ENV("TAURUS_NOFAKE")) {  // not waiting for devices: ignore the timeout
      c.set_pc(c.reg(14));
      return true;
    }
    m.write_guest8(0xD9C3E9CAu + 0x1F, 1);
    *fake_modem = true;
    TLOG(log::Cat::boot, log::Level::Info, "HLE: faking the 'device 0x7C alive' message to the power module");
    c.set_pc(0xF05DA228u | 1);  // tail-call the handler: it returns to our caller
    return true;
  });
  m.cpu.add_exec_hook(0xF05DA234, [fake_modem](Arm926& c) {
    if (!*fake_modem) return false;
    *fake_modem = false;
    c.set_reg(4, 0x7C);
    c.set_pc(0xF05DA236u | 1);
    return true;
  });
  // PATCH (modem out of scope): requests the S40 side routes to device 0x7C (the modem) get a generic answer so the
  // requester does not wait for ever: swapped addresses, message id + 1 (response convention), status byte 0 (OK).
  // Common messages (resource 0xE6 / id 0xF0) are not answered.
  m.cpu.add_exec_hook(0xF05E224C, [&m](Arm926& c) {
    u8 b[12] = {};
    m.read_guest(c.reg(0), b, sizeof b);
    // The ISI router (status 8 = device unreachable) refuses messages for device 0x7C until the modem announces itself;
    // ComMgr (class 0xF07BFE30, phase 0xC012) pings 0x7C and, on failure, defers its start-up phase ack for ever
    // (MTC then never leaves group 1). Pretend the device is routable (messages to it vanish).
    if (!TAURUS_ENV("TAURUS_NOROUTE7C")) m.write_guest8(0xD9C3E9CAu + 0x1F, 1);
    if (TAURUS_ENV("TAURUS_MODEMLOG") && b[1] == 0x7C) {  // debug: everything sent to the (absent) modem
      u8 mm[32] = {};
      m.read_guest(c.reg(0), mm, sizeof mm);
      char t[160];
      int n = std::snprintf(t, sizeof t, "t=%llu to7C:", static_cast<unsigned long long>(m.now()));
      u32 len = mm[4] | (mm[5] << 8);
      for (u32 i = 0; i < 6 + len && i < 32; ++i) n += std::snprintf(t + n, sizeof t - n, " %02x", mm[i]);
      m.fw_log("M7C", t);
    }
    if (b[1] != 0x7C || b[0] != 0 || b[3] == 0xE6 || b[9] == 0xF0) return false;
    if (!TAURUS_ENV("TAURUS_MODEMHLE")) return false;  // experimental, off: the generic answer is not understood
    std::vector<u8> r = {0x00, b[2], 0x7C, b[3], 0, 0, b[7], b[6], b[8], static_cast<u8>(b[9] + 1), 0x00, 0x00};
    boot::isi_inject(m, r, m.now() + 20000);
    return false;
  });
  // PATCH (synthetic PMM item): kernel PMM read 0xF037EBC2(item, index, 0, size, [sp] = out). The PMM area of the flash
  // is empty (not part of the firmware package), every read returns "not found" (0x11). Item 0x2B (power module
  // start-up reason mask, read in 0xF05DB6DE/0xF05DB121) then defaults to 0xFF, which arms the 2 s "start-up not
  // finished" power-off timer (message 0x119). Provide 0x2B = 0 (no start-up condition watched).
  m.cpu.add_exec_hook(0xF037EBC2, [&m](Arm926& c) {
    if (c.reg(0) != 0x2B) return false;
    u32 buf = m.read_guest32(c.reg(13)), n = c.reg(3);
    for (u32 i = 0; i < n && i < 16; ++i) m.write_guest8(buf + i, 0);
    c.set_reg(0, 0);
    c.set_pc(c.reg(14));
    return true;
  });
  // PATCH (start-up self tests that need hardware we do not model): STServer runs ST_EAR_DATA_LOOP_TEST (0xF05F970D),
  // ST_SIM_CLK_LOOP_TEST (0xF05F9C23) and ST_UEM_CBUS_IF_TEST (0xF05FAB9B), which loop audio / SIM clock / CBUS signals
  // through PEARL pins. They report 0x0C (failed); the aggregate makes MTC pick state 8 ("Contact service") instead
  // of NORMAL (0xF05DB2F8). The runner 0xF05F77CC calls the test as test(result_byte*), our hook (after the call, 0xF05F77F0)
  // rewrites the result byte to 0 (pass; the aggregator 0xF05F9296 only applies the fail code 0x0C when the byte is not 0/3/4/0xD) for these three.
  m.cpu.add_exec_hook(0xF05F77F0, [&m](Arm926& c) {
    u32 fn = m.read_guest32(c.reg(13) + 8) & ~1u;
    if (fn == 0xF05F970C || fn == 0xF05F9C22 || fn == 0xF05FAB9A) m.write_guest8(c.reg(4), 0x00);
    return false;
  });
  // PATCH (deep sleep): the idle task (0xF05EF4A3) calls 0xF010B5D4, which copies a routine to SRAM (0x080038BC) that
  // flushes the caches, hands over to the boot ROM (0xFFFF0814, the standby entry) and waits for the DSP semaphore. Not
  // modelled. Run the ordinary WFI routine 0xF0705C00 instead.
  m.cpu.add_exec_hook(0xF010B5D4, [](Arm926& c) {
    c.set_reg(0, 0);
    c.set_pc(0xF0705C00u);  // the kernel's ARM WFI routine (drain write buffer, wait for interrupt); returns via lr
    return true;
  });
  // PATCH (kernel microsecond delay): 0xF0310BC2(us) busy-waits on the free-running counter at 0x20039480 (about 300
  // instructions per microsecond). The ADC/CBUS polling tasks call it constantly, so the CPU never idles. Advance the
  // clock instead of executing the loop.
  m.cpu.add_exec_hook(0xF0310BC2, [&m](Arm926& c) {
    m.skip_cycles(static_cast<u64>(c.reg(0)) * 300);
    c.set_pc(c.reg(14));
    return true;
  });
  // PATCH (CBUS access spacing): the pin read-modify-write routine at 0xF0310880 waits at 0xF03108F0.. until the coarse
  // counter (0x20039490, one tick = 32.768 kHz = 9140 cycles) is at least 4 ticks past the last access, calling the 1 us delay
  // (300 cycles) each pass: ~120 passes per Pearl access, each ending the CPU time slice. Jump most of the wait in one go.
  m.cpu.add_exec_hook(0xF03108F0, [&m](Arm926&) {
    m.skip_cycles(9140ull * 39 / 10);
    return false;
  });
  // PATCH (kernel strlen): Thumb strlen at 0xF01042E8 (r0 = string, returns length). It is one of the hottest routines once the
  // UI runs (20% of the instructions in some phases); do it natively, one page translation per 4 KB instead of ~7 guest
  // instructions per 4 bytes. Falls back to the real code when the string is not mapped. TAURUS_NOHLE_STR=1 disables.
  if (!std::getenv("TAURUS_NOHLE_STR"))
    m.cpu.add_exec_hook(0xF01042E8, [&m](Arm926& c) {
      u32 va = c.reg(0), len = 0;
      for (;;) {
        u32 pa = va;
        if (c.mmu_enabled() && !c.translate(va, pa, Access::Read, false)) return false;
        const u32 n = 0x1000 - (va & 0xFFF);
        for (u32 i = 0; i < n; ++i)
          if (m.bus.read8(pa + i) == 0) { c.set_reg(0, len + i); c.set_pc(c.reg(14)); return true; }
        len += n;
        va += n;
        if (len > 0x10000000u) return false;
      }
    });
  // EXPERIMENT (TAURUS_FORCEPHASE=1): ISA phase handler 0xF03AD5EE compares handled (r6) with completed (r7) objects;
  // when an object defers its completion (state 2) the phase ack is never sent. Force completion.
  if (std::getenv("TAURUS_FORCEPHASE"))
    m.cpu.add_exec_hook(0xF03AD5EE, [](Arm926& c) {
      if (c.reg(6) != c.reg(7)) { std::printf("FORCEPHASE: %u of %u objects done\n", c.reg(7), c.reg(6)); c.set_reg(7, c.reg(6)); }
      return false;
    });
  // No-SIM HLE (default on; TAURUS_SIMREADY=0 disables, other n overrides the value): kernel 0xF044FC9A(0) is polled by the UI
  // (object 0x08 of UI_TASK, MCUSW1 0xF33D8FAE) until it returns 1 or 3; it reads the state byte of the SIMSON/security state machine,
  // which stays in state 4 without a modem. Report 3: no SIM card (the home screen says "No SIM card inserted"); 1 is "SIM ready".
  {
    const char* e = std::getenv("TAURUS_SIMREADY");
    u32 v = e ? static_cast<u32>(std::strtoul(e, nullptr, 0)) : 3;
    if (v)
      m.cpu.add_exec_hook(0xF044FC9A, [v](Arm926& c) {
        if (c.reg(0) != 0) return false;
        c.set_reg(0, v);
        c.set_pc(c.reg(14));
        return true;
      });
  }
  // Security server (task 0x2a object 0x51, handler 0xF0586CB9) keeps its SIM/code state byte at ctx+0x81, initialised to 2
  // ("waiting for the SIM server") and only updated by modem-side messages that never come. UI object 0x07 asks it
  // (res 8 msg 0x11) and defers its start-up ack unless the reply says status 5 (state 0 -> code 0x16, i.e. no SIM).
  {
    static const u32 sec_state = std::getenv("TAURUS_SECSTATE") ? static_cast<u32>(std::strtoul(std::getenv("TAURUS_SECSTATE"), nullptr, 0)) : 0;
    m.cpu.add_exec_hook(0xF05853E8, [&m](Arm926& c) {
      m.write_guest8(c.reg(4) + 0x81, static_cast<u8>(sec_state));
      return false;
    });
  }
  // Secure-storage transform 0xF058B53E(data, len, ...): hands a padded copy of the data to ROM service 0x12 (device-key crypto,
  // 16-byte blocks) and returns the output length; MCUSW1 asserts when it is below 0x10 (fota_menu.dat, ~251 M insns).
  // HLE ROM answers 0 -> make the service an identity transform: status 1, output = the (already copied) input.
  m.cpu.add_exec_hook(0xF058B5C0, [&m](Arm926& c) {
    if (TAURUS_ENV("TAURUS_SECLOG"))
      std::printf("SECXFORM i=%llu r6=%u r4=%08x [4]=%08x [8]=%08x r7=%08x lr=%08x\n", static_cast<unsigned long long>(c.instr_count()), c.reg(6), c.reg(4),
                  m.read_guest32(c.reg(4) + 4), m.read_guest32(c.reg(4) + 8), c.reg(7), c.reg(14));
    if (c.reg(6) == 1) return false;
    c.set_reg(6, 1);
    auto w32 = [&m](u32 a, u32 v) { for (u32 k = 0; k < 4; ++k) m.write_guest8(a + k, static_cast<u8>(v >> (8 * k))); };
    w32(c.reg(4), 1);
    w32(c.reg(4) + 4, m.read_guest32(c.reg(13) + 4));  // output = the padded input copy
    w32(c.reg(4) + 8, c.reg(7));
    return false;
  });
  // Java System.getProperty("wireless.messaging.sms.smsc"), MCUSW1 0xF37FF0F8: asks the SIM/SMS server and blocks the Java thread
  // until the reply comes. There is no modem, so it never comes, and the thread keeps SharedObjects' property lock: every other
  // System.getProperty() (first of all System.<clinit> of each new MIDlet) then waits for ever and the VM spins. Answer like the
  // reply handler 0xF37FF05E does for a reply without an SMSC element: the (empty) string buffer 0xD9D059F0.
  m.cpu.add_exec_hook(0xF37FF0F8, [](Arm926& c) {
    c.set_reg(0, 0xD9D059F0);
    c.set_pc(c.reg(14));
    return true;
  });
  install_dsp_audio(m);
  int n = accelerate_delay_loops(m, 0x08001000, 0x08002E00);
  TLOG(log::Cat::boot, log::Level::Info, "HLE: %d delay loops accelerated in ADA", n);
}

}  // namespace boot
}  // namespace taurus
