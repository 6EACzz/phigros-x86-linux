// Guest address space: one large arena reserved up front, handed out to guest
// mmap() calls, identity mapped (a guest address is the host address of the
// same byte).
//
// Ported from axrb/direct/src/memory.cpp (Windows VirtualAlloc/VirtualProtect/
// vectored exception handler) to POSIX.  The Windows version had to commit
// pages explicitly because a reservation there is dead memory until
// MEM_COMMIT; on Linux mmap(2) already commits lazily, so a mapping becomes
// real host memory the moment AddressSpace::Mmap() installs it, and an
// anonymous page needs no first-touch work at all.  What is left in
// HandleFault() is the one case the kernel cannot decide for us: a large
// file-backed mapping whose content we did not read in up front.  Those pages
// are tracked with a per-mapping bitmap and read in on the fault; after that a
// fault on the same page is a real guest bug.
//
// Everything that is guest memory is valid host memory, so the rest of the
// host layer touches guest buffers directly.  Every such access goes through
// vmm::GuestRead/GuestWrite/GuestString below, which validate the range first:
// a bad guest pointer must return -EFAULT, never take the host process down.
//
// NOTE: InstallFaultHandler() lives in signals.cpp (it owns signal delivery
// for the whole process); this file only provides the address space it calls
// into.

#include "vmm_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>

#ifndef PR_SET_VMA
#define PR_SET_VMA 0x53564d41
#define PR_SET_VMA_ANON_NAME 0
#endif
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <shared_mutex>
#include <string>
#include <vector>

#include "phx/linux_abi_raw.h"

namespace phx {
namespace {

using namespace phx::abi;

// One guest mapping.  Kept even though the host kernel has its own record: the
// guest asks questions the host cannot answer portably (is this range mapped
// at all?  with which of *its* protections?  what do I print in
// /proc/self/maps?).
struct Vma {
  uint64_t start = 0;
  uint64_t end = 0;
  uint32_t prot = PROT_NONE_;
  uint32_t flags = 0;              // MAP_* as the guest passed them
  std::shared_ptr<OpenFile> file;  // file-backed mapping
  uint64_t offset = 0;             // file offset of `start`
  std::string name;                // for /proc/self/maps
  // Large file mappings are not read in up front; one bit per page says which
  // pages the guest has already faulted in (so their content is never re-read
  // over guest writes).
  bool lazy = false;
  // The pages are the file's own (OpenFile::Mmap succeeded): the kernel writes
  // them back, so unmapping must not copy them into the file again.
  bool direct = false;
  std::vector<uint64_t> filled;
};

// runtime.h keeps AddressSpace to the two arena fields on purpose (it is the
// engine-facing contract), so the bookkeeping lives here and every public
// method forwards to it.
struct SpaceState {
  mutable std::shared_mutex lock_;
  uint64_t arena_base = 0;
  uint64_t arena_size = 0;
  std::map<uint64_t, Vma> vmas_;
  uint64_t mmap_top_ = 0;
  uint64_t brk_base_ = 0;
  uint64_t brk_ = 0;
};

SpaceState& S() {
  static SpaceState state;
  return state;
}

// 4 GiB at 0x2000000000 by default: below the arm64 39-bit user limit the
// engine cares about (512 GiB), far above the host heap, and clear of the
// x86_64 shared libraries this process loads (they live near 0x7f...).
constexpr uint64_t kDefaultBase = 0x2000000000ull;  // 128 GiB
constexpr uint64_t kDefaultSize = 4ull << 30;       // 4 GiB
constexpr uint64_t kTopdownGap = 0x10000;           // stay clear of the top
constexpr uint64_t kEagerFileLimit = 64ull << 20;   // read these in at mmap time
// Give anonymous guest mappings a name so /proc/self/smaps shows which part of
// the emulator owns a region.  This is the only attribution that works for
// memory the guest itself allocates: the guest address is not a host symbol, so
// dladdr cannot help.
void TagHostRange(uint64_t addr, uint64_t length, const char* tag) {
  if (!tag || !*tag) return;
  const uintptr_t aligned_start = (static_cast<uintptr_t>(addr) + 4095u) & ~static_cast<uintptr_t>(4095u);
  ::prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, aligned_start,
          static_cast<unsigned long>(length - (aligned_start - addr)), tag);
}


vmm::CodeChangeHook g_code_hook = nullptr;

int host_prot(uint32_t prot) {
  // Guest code is never executed natively (it is translated), so PROT_EXEC only
  // has to remain readable -- and never executable, which also stops the guest
  // from ever running host instructions it wrote into its own memory.
  int host = 0;
  if (prot & (PROT_READ_ | PROT_EXEC_)) host |= PROT_READ;
  if (prot & PROT_WRITE_) host |= PROT_WRITE;
  return host;
}

int host_protect(uint64_t start, uint64_t length, uint32_t prot) {
  if (!length) return 0;
  return ::mprotect(reinterpret_cast<void*>(start), length, host_prot(prot));
}

}  // namespace

// ---------------------------------------------------------------------------
// AddressSpace

AddressSpace& AddressSpace::Get() {
  static AddressSpace space;
  return space;
}

void AddressSpace::Init(uint64_t base, uint64_t size) {
  if (!size) size = kDefaultSize;
  if (!base) base = kDefaultBase;
  size = vmm::PageDown(size);
  if (S().arena_size && S().arena_base == base && size <= S().arena_size) return;

  // MAP_FIXED because the base is a promise to the guest, not a hint: if the
  // host has something there already we want to know now rather than silently
  // relocate and invalidate every address the guest caches.
  void* got = ::mmap(reinterpret_cast<void*>(base), size, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
  if (got == MAP_FAILED) {
    // Any high address works as long as the guest stays inside it.
    got = ::mmap(nullptr, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (got == MAP_FAILED) {
      std::fprintf(stderr, "[phx] memory: cannot reserve a %llu MiB guest arena: %s\n",
                   (unsigned long long)(size >> 20), std::strerror(errno));
      return;
    }
    base = reinterpret_cast<uint64_t>(got);
  }
  // Keep the public accessors (runtime.h) in step with the state above.
  arena_base_ = base;
  arena_size_ = size;
  S().arena_base = base;
  S().arena_size = size;
  {
    std::unique_lock<std::shared_mutex> held(S().lock_);
    S().vmas_.clear();
    S().mmap_top_ = vmm::PageDown(S().arena_base + S().arena_size - kTopdownGap);
    S().brk_base_ = S().brk_ = 0;
  }
  std::fprintf(stderr, "[phx] memory: guest arena %llx-%llx (%llu MiB)\n", (unsigned long long)S().arena_base,
               (unsigned long long)(S().arena_base + S().arena_size), (unsigned long long)(S().arena_size >> 20));
}

bool owns_range(uint64_t start, uint64_t end) {
  if (!S().arena_size || end <= start) return false;
  return start >= S().arena_base && end <= S().arena_base + S().arena_size;
}

bool range_free_locked(uint64_t start, uint64_t end) {
  if (!owns_range(start, end)) return false;
  auto it = S().vmas_.upper_bound(start);
  if (it != S().vmas_.begin()) {
    auto prev = std::prev(it);
    if (prev->second.end > start) return false;
  }
  return it == S().vmas_.end() || it->first >= end;
}

uint64_t find_free_locked(uint64_t length, uint64_t hint) {
  // A hint is honoured when it is free (Linux treats it as a hint, not a
  // demand, which matters for the guest's "map anywhere" calls).
  if (hint) {
    uint64_t at = vmm::PageDown(hint);
    if (range_free_locked(at, at + length)) return at;
  }
  // Top-down first fit from the allocation cursor, then a sweep from the top,
  // like Linux's mmap_base allocator.  S().mmap_top_ keeps consecutive anonymous
  // mappings adjacent instead of re-walking every VMA each time.
  const uint64_t arena_top = S().arena_base + S().arena_size;
  for (uint64_t from : {S().mmap_top_, arena_top}) {
    if (from > arena_top) from = arena_top;
    uint64_t top = vmm::PageDown(from);
    if (top < S().arena_base || top - S().arena_base < length) continue;
    for (auto it = std::make_reverse_iterator(S().vmas_.lower_bound(top)); it != S().vmas_.rend(); ++it) {
      if (it->second.start < S().arena_base) break;
      if (it->second.end <= top && top - it->second.end >= length) return top - length;
      top = it->second.start;
    }
    if (top >= S().arena_base && top - S().arena_base >= length) return top - length;
  }
  return 0;
}

void split_locked(uint64_t at) {
  auto it = S().vmas_.upper_bound(at);
  if (it == S().vmas_.begin()) return;
  --it;
  Vma& vma = it->second;
  if (at <= vma.start || at >= vma.end) return;
  Vma tail = vma;
  tail.start = at;
  if (tail.file) tail.offset = vma.offset + (at - vma.start);
  if (tail.lazy) {
    // Recompute the bit map for the tail: page i of the tail is page
    // (at - vma.start)/4096 + i of the original.
    const uint64_t shift = (at - vma.start) / vmm::kPageSize;
    const uint64_t pages = (tail.end - tail.start) / vmm::kPageSize;
    std::vector<uint64_t> bits((pages + 63) / 64, 0);
    for (uint64_t i = 0; i < pages; ++i) {
      const uint64_t src = shift + i;
      if (src / 64 < vma.filled.size() && (vma.filled[src / 64] >> (src % 64)) & 1) bits[i / 64] |= 1ull << (i % 64);
    }
    tail.filled = std::move(bits);
    const uint64_t keep_pages = shift;
    vma.filled.resize((keep_pages + 63) / 64);
  }
  vma.end = at;
  S().vmas_.emplace(at, std::move(tail));
}

void unmap_locked(uint64_t start, uint64_t end) {
  split_locked(start);
  split_locked(end);
  auto it = S().vmas_.lower_bound(start);
  while (it != S().vmas_.end() && it->first < end) {
    Vma& vma = it->second;
    // Write back what was touched; the file is the shared object.
    if (vma.file && !vma.direct && !vma.lazy && (vma.flags & MAP_SHARED_) && (vma.prot & PROT_WRITE_)) {
      // A private-copy mapping of a file: give the file its pages back.  Lazy
      // mappings are skipped because their unread pages are PROT_NONE and
      // never held anything of the guest's.
      const uint64_t len = vma.end - vma.start;
      (void)vma.file->Write(reinterpret_cast<const void*>(vma.start), len, vma.offset, true);
    }
    ::munmap(reinterpret_cast<void*>(vma.start), vma.end - vma.start);
    // The arena was one PROT_NONE reservation; unmapping a piece leaves a hole
    // later mappings must not be handed blindly, so put the reservation back.
    // MAP_NORESERVE keeps it free of commit accounting.
    if (::mmap(reinterpret_cast<void*>(vma.start), vma.end - vma.start, PROT_NONE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED) {
      // Falling back is harmless: owns_range() still guards the arena.
    }
    it = S().vmas_.erase(it);
  }
}

bool fill_locked(const Vma& vma, uint64_t start, uint64_t end, const uint8_t* content) {
  if (host_protect(start, end - start, vma.prot | PROT_WRITE_) != 0) return false;
  if (content) {
    std::memcpy(reinterpret_cast<void*>(start), content, end - start);
  } else if (vma.file) {
    const uint64_t file_offset = vma.offset + (start - vma.start);
    int64_t got = vma.file->Read(reinterpret_cast<void*>(start), end - start, file_offset, true);
    if (got < 0) got = 0;
    // Bytes past the end of the file read as zero, as on Linux.
    if (static_cast<uint64_t>(got) < end - start)
      std::memset(reinterpret_cast<void*>(start + got), 0, end - start - static_cast<uint64_t>(got));
  }
  return host_protect(start, end - start, vma.prot) == 0;
}

int fill_file(std::unique_lock<std::shared_mutex>& held, uint64_t start, uint64_t end) {
  // [start, end) lies in one file mapping.  Its content is read with the lock
  // released so a disk read does not stall every other thread's mappings.
  auto it = std::prev(S().vmas_.upper_bound(start));
  const std::shared_ptr<OpenFile> file = it->second.file;
  const uint64_t offset = it->second.offset + (start - it->second.start);
  thread_local std::vector<uint8_t> content;
  content.resize(end - start);
  held.unlock();
  int64_t got = file->Read(content.data(), end - start, offset, true);
  if (got < 0) got = 0;
  if (static_cast<uint64_t>(got) < end - start)
    std::memset(content.data() + got, 0, end - start - static_cast<uint64_t>(got));
  held.lock();
  // 0 if the mapping changed meanwhile and the caller should look again.
  it = S().vmas_.upper_bound(start);
  if (it == S().vmas_.begin()) return 0;
  Vma& vma = std::prev(it)->second;
  if (vma.file != file || vma.end < end || vma.prot == PROT_NONE_) return 0;
  if (vma.offset + (start - vma.start) != offset) return 0;
  if (vma.lazy) {
    const uint64_t first = (start - vma.start) / vmm::kPageSize;
    const uint64_t pages = (end - start) / vmm::kPageSize;
    if ((first + pages + 63) / 64 > vma.filled.size()) vma.filled.resize((first + pages + 63) / 64, 0);
    for (uint64_t i = 0; i < pages; ++i) vma.filled[(first + i) / 64] |= 1ull << ((first + i) % 64);
  }
  return fill_locked(vma, start, end, content.data()) ? 1 : -1;
}

int64_t map_locked(uint64_t addr, uint64_t length, uint32_t prot, uint32_t flags,
                                 std::shared_ptr<OpenFile> file, uint64_t offset, const std::string& name) {
  length = vmm::PageUp(length);
  if (!length) return -EINVAL_;
  uint64_t start;
  if (flags & (MAP_FIXED_ | MAP_FIXED_NOREPLACE_)) {
    if (!vmm::PageAligned(addr)) return -EINVAL_;
    start = addr;
    if (!owns_range(start, start + length)) {
      std::fprintf(stderr, "[phx] memory: MAP_FIXED %llx+%llx outside the guest arena\n", (unsigned long long)addr,
                   (unsigned long long)length);
      return -ENOMEM_;
    }
    if ((flags & MAP_FIXED_NOREPLACE_) && !(flags & MAP_FIXED_) && !range_free_locked(start, start + length))
      return -EEXIST_;
    unmap_locked(start, start + length);
  } else {
    start = find_free_locked(length, addr);
    if (!start) return -ENOMEM_;
  }

  // A file that can map itself does it directly: the pages are then the file's
  // own pages, shared writes reach the file without a copy, and no read loop
  // runs here.  The mapping has to land exactly on `start` (identity mapping),
  // so MAP_FIXED is passed along; an OpenFile that cannot do this returns
  // -ENOSYS and the read-through path below takes over.
  if (file && prot != PROT_NONE_ && !(flags & MAP_ANONYMOUS_)) {
    uint64_t landed = 0;
    if (file->Mmap(start, length, prot, flags | MAP_FIXED_, offset, &landed) == 0 && landed == start) {
      Vma direct;
      direct.start = start;
      direct.end = start + length;
      direct.prot = prot;
      direct.flags = flags & ~(MAP_FIXED_ | MAP_FIXED_NOREPLACE_);
      direct.direct = true;
      direct.file = std::move(file);
      direct.offset = offset;
      direct.name = name;
      if (direct.name.empty()) direct.name = direct.file->Path();
      if (!(flags & (MAP_FIXED_ | MAP_FIXED_NOREPLACE_)) && start <= S().mmap_top_)
        S().mmap_top_ = start;
      S().vmas_.emplace(start, std::move(direct));
      if (g_code_hook) g_code_hook(start, length);
      return static_cast<int64_t>(start);
    }
  }

  // Ask the host kernel for exactly this range.  File mappings are created
  // writable so their content can be read in, then narrowed to the requested
  // protection.
  const uint32_t create_prot = file ? (PROT_READ_ | PROT_WRITE_) : prot;
  void* got = ::mmap(reinterpret_cast<void*>(start), length, host_prot(create_prot),
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | (flags & MAP_NORESERVE_ ? MAP_NORESERVE : 0), -1, 0);
  if (got == MAP_FAILED) return -ENOMEM_;

  Vma vma;
  vma.start = start;
  vma.end = start + length;
  vma.prot = prot;
  vma.flags = flags & ~(MAP_FIXED_ | MAP_FIXED_NOREPLACE_);
  vma.file = std::move(file);
  vma.offset = offset;
  vma.name = name;
  if (vma.file && vma.name.empty()) vma.name = vma.file->Path();
  if (!(flags & (MAP_FIXED_ | MAP_FIXED_NOREPLACE_)) && start <= S().mmap_top_) S().mmap_top_ = start;

  if (vma.file && prot != PROT_NONE_) {
    if (length <= kEagerFileLimit) {
      // Read the whole mapping in now (a library image, an APK's zip header).
      vma.lazy = false;
      auto inserted = S().vmas_.emplace(start, std::move(vma)).first;
      uint8_t buffer[65536];
      Vma& placed = inserted->second;
      for (uint64_t at = placed.start; at < placed.end;) {
        const uint64_t chunk = std::min<uint64_t>(placed.end - at, sizeof buffer);
        int64_t read = placed.file->Read(buffer, chunk, placed.offset + (at - placed.start), true);
        if (read < 0) read = 0;
        if (static_cast<uint64_t>(read) < chunk) std::memset(buffer + read, 0, chunk - static_cast<uint64_t>(read));
        host_protect(at, chunk, PROT_READ_ | PROT_WRITE_);
        std::memcpy(reinterpret_cast<void*>(at), buffer, chunk);
        at += chunk;
      }
      host_protect(placed.start, placed.end - placed.start, placed.prot);
      if (g_code_hook) g_code_hook(placed.start, placed.end - placed.start);
      return static_cast<int64_t>(start);
    }
    // Large: do not read it in now.  The pages are left PROT_NONE so the first
    // access raises SIGSEGV, the fault handler asks HandleFault(), and only the
    // 64 KiB around the fault are read (see fill_file).  Reading them in
    // eagerly would stall every big mapping on the file, and mapping them
    // accessible-but-zero would hand the guest zeros where the file has data.
    vma.lazy = true;
    vma.filled.assign((length / vmm::kPageSize + 63) / 64, 0);
    S().vmas_.emplace(start, std::move(vma));
    host_protect(start, length, PROT_NONE_);
    if (g_code_hook) g_code_hook(start, length);
    return static_cast<int64_t>(start);
  }
  S().vmas_.emplace(start, std::move(vma));
  host_protect(start, length, prot);
  if (::getenv("PHX_BIGMAP")) TagHostRange(start, length, "guest-anon");
  if (g_code_hook) g_code_hook(start, length);
  return static_cast<int64_t>(start);
}

int64_t AddressSpace::Mmap(uint64_t addr, uint64_t length, uint32_t prot, uint32_t flags,
                           std::shared_ptr<OpenFile> file, uint64_t offset) {
  if (::getenv("PHX_BIGMAP") && length >= (16ull << 20)) {
    std::fprintf(stderr, "[bigmap] addr=0x%llx len=%lluMB prot=%u flags=0x%x file=%s off=0x%llx\n",
                 (unsigned long long)addr, (unsigned long long)(length >> 20), prot, flags,
                 file ? file->Path().c_str() : "-", (unsigned long long)offset);
  }
  if (offset & vmm::kPageMask) return -EINVAL_;
  if (!length || length > (1ull << 46)) return -EINVAL_;
  if (!file && !(flags & MAP_ANONYMOUS_)) return -EINVAL_;
  if (file && file->IsDirectory()) return -ENODEV_;
  std::unique_lock<std::shared_mutex> held(S().lock_);
  if (!S().arena_size) return -ENOMEM_;
  return map_locked(addr, length, prot, flags, std::move(file), offset, "");
}

int64_t AddressSpace::Munmap(uint64_t addr, uint64_t length) {
  if (!vmm::PageAligned(addr)) return -EINVAL_;
  if (!length) return -EINVAL_;
  if (!S().arena_size) return 0;
  const uint64_t end = addr + vmm::PageUp(length);
  if (end < addr) return -EINVAL_;
  std::unique_lock<std::shared_mutex> held(S().lock_);
  if (!owns_range(addr, end)) return 0;
  unmap_locked(addr, end);
  // Freed space below the cursor is picked up again on the next sweep.
  if (g_code_hook) g_code_hook(addr, end - addr);
  return 0;
}

int64_t AddressSpace::Mprotect(uint64_t addr, uint64_t length, uint32_t prot) {
  if (!vmm::PageAligned(addr)) return -EINVAL_;
  if (!length) return 0;
  const uint64_t end = addr + vmm::PageUp(length);
  if (end < addr) return -EINVAL_;
  if (!S().arena_size) return 0;
  std::unique_lock<std::shared_mutex> held(S().lock_);
  if (!owns_range(addr, end)) return -ENOMEM_;
  // The whole range must be mapped.
  for (uint64_t at = addr; at < end;) {
    auto it = S().vmas_.upper_bound(at);
    if (it == S().vmas_.begin()) return -ENOMEM_;
    --it;
    if (it->second.end <= at) return -ENOMEM_;
    at = it->second.end;
  }
  split_locked(addr);
  split_locked(end);
  // A lazy file mapping is still PROT_NONE on the host: handing it a real
  // protection without reading it in would show the guest zeros where the file
  // has data, so fill it first (this is what mprotect after a PROT_NONE mmap
  // does in the reference loader).
  std::vector<std::pair<uint64_t, uint64_t>> fill;
  for (auto it = S().vmas_.lower_bound(addr); it != S().vmas_.end() && it->first < end; ++it)
    if (it->second.lazy) fill.emplace_back(it->second.start, it->second.end);
  for (const auto& range : fill) fill_file(held, range.first, range.second);
  for (auto it = S().vmas_.lower_bound(addr); it != S().vmas_.end() && it->first < end; ++it) {
    it->second.prot = prot;
    host_protect(it->second.start, it->second.end - it->second.start, prot);
  }
  if (g_code_hook) g_code_hook(addr, end - addr);
  return 0;
}

int64_t AddressSpace::Mremap(uint64_t old_addr, uint64_t old_size, uint64_t new_size, uint32_t flags,
                             uint64_t new_addr) {
  if (!vmm::PageAligned(old_addr)) return -EINVAL_;
  old_size = vmm::PageUp(old_size);
  new_size = vmm::PageUp(new_size);
  if (!new_size) return -EINVAL_;
  std::unique_lock<std::shared_mutex> held(S().lock_);
  auto it = S().vmas_.upper_bound(old_addr);
  if (it == S().vmas_.begin()) return -EFAULT_;
  --it;
  if (it->second.end <= old_addr) return -EFAULT_;
  Vma original = it->second;
  old_size = std::min(old_size, original.end - old_addr);

  if (new_size <= old_size && !(flags & MREMAP_FIXED_)) {
    if (new_size < old_size) unmap_locked(old_addr + new_size, old_addr + old_size);
    return static_cast<int64_t>(old_addr);
  }
  // Grow in place when the following range is free.
  if (!(flags & MREMAP_FIXED_) && old_addr + old_size == original.end &&
      range_free_locked(old_addr + old_size, old_addr + new_size)) {
    const uint64_t grow_from = old_addr + old_size;
    // A lazy file mapping's old pages are PROT_NONE, and so must the new ones
    // be: content comes back on the first fault, never as zeros.
    const int grow_prot = original.lazy ? PROT_NONE : host_prot(original.prot);
    if (::mmap(reinterpret_cast<void*>(grow_from), new_size - old_size, grow_prot,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
      return -ENOMEM_;
    S().vmas_.erase(old_addr);
    Vma grown = original;
    grown.end = old_addr + new_size;
    if (grown.lazy) grown.filled.resize((new_size / vmm::kPageSize + 63) / 64, 0);
    S().vmas_.emplace(old_addr, std::move(grown));
    if (g_code_hook) g_code_hook(grow_from, new_size - old_size);
    return static_cast<int64_t>(old_addr);
  }
  if (!(flags & MREMAP_MAYMOVE_)) return -ENOMEM_;

  const uint64_t target = (flags & MREMAP_FIXED_) ? vmm::PageDown(new_addr) : find_free_locked(new_size, 0);
  if (!target || !owns_range(target, target + new_size)) return -ENOMEM_;
  // The pages about to be copied may still be PROT_NONE (a lazy file mapping);
  // read them in first so the memcpy below cannot fault.
  if (original.lazy) fill_file(held, old_addr, old_addr + old_size);
  if (::getenv("PHX_BIGMAP") && (old_size >= (16ull << 20) || new_size >= (16ull << 20))) {
    std::fprintf(stderr, "[bigmap] mremap old=0x%llx %lluMB -> %lluMB flags=0x%x lazy=%d file=%s\n",
                 (unsigned long long)old_addr, (unsigned long long)(old_size >> 20),
                 (unsigned long long)(new_size >> 20), flags, original.lazy ? 1 : 0,
                 original.file ? original.file->Path().c_str() : "-");
  }
  if (flags & MREMAP_FIXED_) unmap_locked(target, target + new_size);
  // Allocate the new range writable, copy, then apply the mapping's own
  // protection.  (The host's mremap(2) could move pages, but the guest offset
  // bookkeeping above is ours, so copy like the Windows reference did.)
  if (::mmap(reinterpret_cast<void*>(target), new_size, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
    return -ENOMEM_;
  std::memcpy(reinterpret_cast<void*>(target), reinterpret_cast<const void*>(old_addr), std::min(old_size, new_size));
  Vma moved = original;
  moved.start = target;
  moved.end = target + new_size;
  if (moved.file) moved.offset = original.offset + (old_addr - original.start);
  if (moved.lazy) moved.filled.assign((new_size / vmm::kPageSize + 63) / 64, 0);
  unmap_locked(old_addr, old_addr + old_size);
  S().vmas_.emplace(target, std::move(moved));
  host_protect(target, new_size, original.prot);
  if (g_code_hook) g_code_hook(target, new_size);
  return static_cast<int64_t>(target);
}

int64_t AddressSpace::Madvise(uint64_t addr, uint64_t length, int advice) {
  if (!vmm::PageAligned(addr)) return -EINVAL_;
  if (!length) return 0;
  const uint64_t end = addr + vmm::PageUp(length);
  if (end < addr) return -EINVAL_;
  if (!S().arena_size) return 0;
  std::unique_lock<std::shared_mutex> held(S().lock_);
  if (!owns_range(addr, end)) return 0;
  // Everything the guest asks for maps onto a host madvise() with the same
  // advice number; the host kernel drops pages on DONTNEED/FREE/REMOVE and a
  // fresh touch reads zeros (or the file) as Linux promises.
  if (::madvise(reinterpret_cast<void*>(addr), end - addr, advice) != 0 && errno != EINVAL) {
    // Unknown advice for this kernel: not fatal, the guest only uses it as a
    // performance hint.
  }
  return 0;
}

int64_t AddressSpace::Mlock(uint64_t addr, uint64_t length, bool lock) {
  if (!vmm::PageAligned(addr)) return -EINVAL_;
  if (!length) return 0;
  const uint64_t end = addr + vmm::PageUp(length);
  if (end < addr) return -EINVAL_;
  if (!S().arena_size) return 0;
  {
    std::shared_lock<std::shared_mutex> held(S().lock_);
    if (!owns_range(addr, end)) return -ENOMEM_;
  }
  const int r = lock ? ::mlock(reinterpret_cast<void*>(addr), end - addr)
                     : ::munlock(reinterpret_cast<void*>(addr), end - addr);
  return r < 0 ? -errno : 0;
}

// ---------------------------------------------------------------------------
// Faults

bool AddressSpace::HandleFault(uint64_t addr, bool write, bool execute) {
  (void)execute;
  addr = vmm::Untag(addr);
  if (!owns_range(addr, addr + 1)) return false;
  std::unique_lock<std::shared_mutex> held(S().lock_);
  auto it = S().vmas_.upper_bound(addr);
  if (it == S().vmas_.begin()) return false;
  --it;
  const Vma& vma = it->second;
  if (addr >= vma.end) return false;
  if (vma.prot == PROT_NONE_) return false;
  if (write && !(vma.prot & PROT_WRITE_)) return false;
  // Anonymous pages are complete the moment they are mapped, so a fault there
  // is a real bug in the guest (and the handler will report SIGSEGV).
  if (!vma.file || !vma.lazy) return false;
  const uint64_t page = vmm::PageDown(addr);
  const uint64_t index = (page - vma.start) / vmm::kPageSize;
  if (index / 64 < vma.filled.size() && (vma.filled[index / 64] >> (index % 64)) & 1) {
    // Already read in: a genuine protection violation.
    return false;
  }
  // Read in one chunk of file content around the fault.
  const uint64_t run = 65536;
  const uint64_t start = std::max(vma.start, page & ~(run - 1));
  const uint64_t end = std::min(vma.end, start + run);
  const int filled = fill_file(held, start, end);
  return filled > 0;
}

// ---------------------------------------------------------------------------
// Queries

bool AddressSpace::AnyExec(uint64_t addr, uint64_t len) const {
  std::shared_lock<std::shared_mutex> held(S().lock_);
  const uint64_t end = addr + len;
  if (end < addr) return false;
  auto it = S().vmas_.upper_bound(addr);
  if (it != S().vmas_.begin()) --it;
  for (; it != S().vmas_.end() && it->first < end; ++it)
    if (it->second.end > addr && (it->second.prot & PROT_EXEC_)) return true;
  return false;
}

bool AddressSpace::AnyMapped(uint64_t addr, uint64_t len) const {
  std::shared_lock<std::shared_mutex> held(S().lock_);
  const uint64_t end = addr + len;
  if (end < addr) return true;
  auto it = S().vmas_.upper_bound(addr);
  if (it != S().vmas_.begin()) --it;
  for (; it != S().vmas_.end() && it->first < end; ++it)
    if (it->second.end > addr) return true;
  return false;
}

bool Check(uint64_t addr, uint64_t len, uint32_t prot) {
  addr = vmm::Untag(addr);
  if (!len) return true;
  if (addr + len <= addr) return false;
  std::shared_lock<std::shared_mutex> held(S().lock_);
  const uint64_t end = addr + len;
  for (uint64_t at = addr; at < end;) {
    auto it = S().vmas_.upper_bound(at);
    if (it == S().vmas_.begin()) return false;
    --it;
    if (it->second.end <= at) return false;
    if ((it->second.prot & prot) != prot) return false;
    at = it->second.end;
  }
  return true;
}

namespace {
std::atomic<uint64_t> g_stack_start{0};
}

void AddressSpace::NameRange(uint64_t addr, uint64_t len, const std::string& name) {
  if (name == "[stack]") g_stack_start.store(addr, std::memory_order_relaxed);
  std::unique_lock<std::shared_mutex> held(S().lock_);
  const uint64_t end = addr + vmm::PageUp(len);
  split_locked(addr);
  split_locked(end);
  for (auto it = S().vmas_.lower_bound(addr); it != S().vmas_.end() && it->first < end; ++it) it->second.name = name;
  // Tell the host kernel too, so host-side debuggers that look at this
  // process's real /proc/self/maps see the same labels.
  if (end > addr) {
    const std::string label = "phx:" + name;
    if (::prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, addr, end - addr,
                reinterpret_cast<unsigned long>(label.c_str())) != 0) {
      // Best effort: naming is diagnostic only.
    }
  }
}

std::string MapsText() {
  std::shared_lock<std::shared_mutex> held(S().lock_);
  std::string text;
  char line[512];
  for (const auto& [start, vma] : S().vmas_) {
    std::snprintf(line, sizeof line, "%llx-%llx %c%c%c%c %08llx 00:00 0", (unsigned long long)vma.start,
                  (unsigned long long)vma.end, (vma.prot & PROT_READ_) ? 'r' : '-', (vma.prot & PROT_WRITE_) ? 'w' : '-',
                  (vma.prot & PROT_EXEC_) ? 'x' : '-', (vma.flags & MAP_SHARED_) ? 's' : 'p',
                  (unsigned long long)vma.offset);
    text += line;
    if (!vma.name.empty()) {
      text.append(73 - std::min<size_t>(72, std::strlen(line)), ' ');
      text += vma.name;
    }
    text += '\n';
  }
  return text;
}

uint64_t MappedBytes() {
  std::shared_lock<std::shared_mutex> held(S().lock_);
  uint64_t total = 0;
  for (const auto& [start, vma] : S().vmas_) total += vma.end - vma.start;
  return total;
}

void SetBrkBase(uint64_t base) {
  std::unique_lock<std::shared_mutex> held(S().lock_);
  S().brk_base_ = S().brk_ = vmm::PageUp(base);
}

int64_t Brk(uint64_t addr) {
  std::unique_lock<std::shared_mutex> held(S().lock_);
  if (!S().brk_base_) return 0;
  // brk(0) and out-of-range requests just report the current break, as Linux
  // does (the program then notices by comparing).
  if (!addr || addr < S().brk_base_ || addr > S().brk_base_ + (8ull << 30)) {
    if (std::getenv("PHX_BRK_DEBUG"))
      std::fprintf(stderr, "[phx] brk out-of-range addr=0x%llx base=0x%llx cur=0x%llx\n",
                   (unsigned long long)addr, (unsigned long long)S().brk_base_,
                   (unsigned long long)S().brk_);
    return static_cast<int64_t>(S().brk_);
  }
  const uint64_t want = vmm::PageUp(addr), have = vmm::PageUp(S().brk_);
  if (want > have) {
    if (!range_free_locked(have, want)) {
      if (std::getenv("PHX_BRK_DEBUG"))
        std::fprintf(stderr, "[phx] brk busy have=0x%llx want=0x%llx\n", (unsigned long long)have,
                     (unsigned long long)want);
      return static_cast<int64_t>(S().brk_);
    }
    if (map_locked(have, want - have, PROT_READ_ | PROT_WRITE_, MAP_PRIVATE_ | MAP_ANONYMOUS_ | MAP_FIXED_, nullptr, 0,
                   "[heap]") < 0)
      return static_cast<int64_t>(S().brk_);
  } else if (want < have) {
    unmap_locked(want, have);
  }
  S().brk_ = addr;
  return static_cast<int64_t>(S().brk_);
}

void LowerAllocationTop(uint64_t addr) {
  std::unique_lock<std::shared_mutex> held(S().lock_);
  if (!addr) return;
  const uint64_t at = vmm::PageDown(addr);
  if (at && at < S().mmap_top_) S().mmap_top_ = at;
}

// ---------------------------------------------------------------------------
// Free functions

namespace vmm {

bool GuestRead(uint64_t addr, void* out, size_t len) {
  if (!len) return true;
  addr = Untag(addr);
  if (addr < 0x10000) return false;
  // Populate() checks the protection and reads in any lazy file pages, so the
  // memcpy below can never fault on a page the host has not touched yet.
  if (!Populate(addr, len)) return false;
  std::memcpy(out, reinterpret_cast<const void*>(addr), len);
  return true;
}

bool GuestWrite(uint64_t addr, const void* data, size_t len) {
  if (!len) return true;
  addr = Untag(addr);
  if (addr < 0x10000) return false;
  if (!Check(addr, len, PROT_WRITE_)) return false;
  if (!Populate(addr, len)) return false;
  std::memcpy(reinterpret_cast<void*>(addr), data, len);
  return true;
}

bool GuestString(uint64_t addr, std::string& out, size_t max) {
  addr = Untag(addr);
  if (addr < 0x10000) return false;
  out.clear();
  for (size_t n = 0; n < max; ++n) {
    uint8_t c = 0;
    if (!GuestRead(addr + n, &c, 1)) return false;
    if (!c) return true;
    out.push_back(static_cast<char>(c));
  }
  return true;
}

bool Populate(uint64_t addr, uint64_t len) {
  if (!len) return true;
  addr = Untag(addr);
  if (addr + len <= addr) return false;
  if (!Check(addr, len, PROT_READ_)) return false;
  // Anonymous pages are complete as soon as they are mapped, but a large file
  // mapping is still PROT_NONE until something reads it in.  Host code that is
  // about to touch a range in bulk (the loader, a syscall copying a buffer in,
  // the initial stack) cannot afford a SIGSEGV there, so fill those pages now.
  std::unique_lock<std::shared_mutex> held(S().lock_);
  auto it = S().vmas_.upper_bound(addr);
  if (it != S().vmas_.begin()) --it;
  for (; it != S().vmas_.end() && it->first < addr + len; ++it) {
    Vma& vma = it->second;
    if (!vma.lazy || !vma.file) continue;
    const uint64_t from = std::max(addr, vma.start);
    const uint64_t to = std::min(addr + len, vma.end);
    if (from >= to) continue;
    if (fill_file(held, vmm::PageDown(from), vmm::PageUp(to)) < 0) return false;
  }
  return true;
}

bool Check(uint64_t addr, uint64_t len, uint32_t prot) { return phx::Check(addr, len, prot); }
bool AnyExec(uint64_t addr, uint64_t len) { return AddressSpace::Get().AnyExec(addr, len); }
bool IsInitialized() { return S().arena_size != 0; }
uint64_t ArenaBase() { return S().arena_base; }
uint64_t ArenaEnd() { return S().arena_base + S().arena_size; }

void SetBrkBase(uint64_t base) { phx::SetBrkBase(base); }
int64_t Brk(uint64_t addr) { return phx::Brk(addr); }
uint64_t BrkValue() { return static_cast<uint64_t>(phx::Brk(0)); }

void NameRange(uint64_t addr, uint64_t len, const std::string& name) {
  AddressSpace::Get().NameRange(addr, len, name);
}
std::string MapsText() { return phx::MapsText(); }
uint64_t StackStart() { return g_stack_start.load(std::memory_order_relaxed); }
uint64_t MappedBytes() { return phx::MappedBytes(); }
void LowerAllocationTop(uint64_t addr) { phx::LowerAllocationTop(addr); }
void SetCodeChangeHook(CodeChangeHook hook) { g_code_hook = hook; }

bool OverlapsGuest(uint64_t addr, uint64_t len) {
  addr = Untag(addr);
  if (!len) return false;
  const uint64_t end = addr + len;
  if (end <= addr) return true;
  if (!S().arena_size) return false;
  return addr < ArenaEnd() && end > ArenaBase();
}

}  // namespace vmm
}  // namespace phx
