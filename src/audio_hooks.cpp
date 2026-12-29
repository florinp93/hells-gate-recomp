#include "guest_access.h"
#include "guest_memory.h"

#include <rex/hook.h>
#include <rex/logging/macros.h>
#include <rex/ppc/context.h>

#include <atomic>
#include <cstdint>

REX_EXTERN(__imp__sub_824364F0);
REX_HOOK_RAW(sub_824364F0) {
  if (ctx.r3.u32 != 0) {
    __imp__sub_824364F0(ctx, base);
    return;
  }
  static std::atomic<uint32_t> count{0};
  uint32_t n = ++count;
  if (n <= 20) {
    REXLOG_WARN("AUDIO: voice requested with no decoder (lr {:08X} r4 {:08X} r5 {:08X}), sound "
                "skipped ({} so far)",
                uint32_t(ctx.lr), ctx.r4.u32, ctx.r5.u32, n);
  }
  ctx.r3.u64 = 0;
}

REX_EXTERN(__imp__sub_8243FF98);
REX_HOOK_RAW(sub_8243FF98) {
  if (ctx.r3.u32 != 0) {
    __imp__sub_8243FF98(ctx, base);
    return;
  }
  static std::atomic<uint32_t> count{0};
  uint32_t n = ++count;
  if (n <= 20) {
    REXLOG_WARN("AUDIO: voice started with no sound entry (lr {:08X} r6 {:08X}), sound "
                "skipped ({} so far)",
                uint32_t(ctx.lr), ctx.r6.u32, n);
  }
  ctx.r3.u64 = 0;
}

bool SoundBankListEndHook(rex::ppc::Register& node) {
  if (node.u32 >= 12 && guest::Readable(node.u32 - 12, 52)) return false;
  static std::atomic<uint32_t> count{0};
  uint32_t n = ++count;
  if (n <= 20) {
    REXLOG_WARN("AUDIO: sound bank list ends in an unreadable entry {:08X}, sound skipped "
                "({} so far)",
                node.u32, n);
  }
  return true;
}

REX_EXTERN(__imp__sub_82460DB0);
REX_HOOK_RAW(sub_82460DB0) {
  const uint32_t channel = ctx.r3.u32;
  const uint32_t block = ctx.r6.u32;
  if (guest::Readable(block, 8)) {
    const uint32_t size = guest::Load32(base, block) >> 2;
    if (size >= 4 && guest::Readable(block, size)) {
      __imp__sub_82460DB0(ctx, base);
      return;
    }
  }
  static std::atomic<uint32_t> count{0};
  uint32_t n = ++count;
  if (n <= 20) {
    REXLOG_WARN("AUDIO: stream block {:08X} is damaged (channel {} of {:08X}), block skipped "
                "({} so far)",
                block, ctx.r4.u32, ctx.r5.u32, n);
  }
  guest::Store32(base, channel + 4, block);
  guest::Store32(base, channel + 8, 0);
  guest::Store32(base, channel + 20, 0);
  ctx.r3.u64 = 0;
}
