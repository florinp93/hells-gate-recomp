#pragma once

#include <cstdint>

#include <rex/memory/utils.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

namespace guest {

inline bool Readable(uint32_t address, uint32_t size) {
  if (!size || address + size < address) return false;
  auto* heap = rex::system::kernel_memory()->LookupHeap(address);
  if (!heap) return false;
  auto access = heap->QueryRangeAccess(address, address + size - 1);
  return (uint32_t(access) & uint32_t(rex::memory::PageAccess::kReadOnly)) != 0;
}

}  // namespace guest
