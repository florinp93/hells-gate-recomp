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
