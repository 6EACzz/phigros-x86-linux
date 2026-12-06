// Guest program startup: load an arm64 ELF, map its interpreter (the Android
// linker) and build the initial stack the way the kernel does.
//
// Ported from axrb/direct/src/exec.cpp.  The Windows original read the file
// through its own OpenFile wrapper and updated a Windows-specific process
// record; here the file comes from the same OpenFile abstraction the guest syscalls
// use (so the loader can only see what the guest could see) and the process
// fields are the ones runtime.h defines.

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "phx/linux_abi_raw.h"
#include "phx/runtime.h"
#include "sysroot_internal.h"
#include "vmm_internal.h"

namespace phx {
namespace {

using namespace phx::abi;

#pragma pack(push, 1)
struct Elf64Header {
  uint8_t ident[16];
  uint16_t type, machine;
  uint32_t version;
  uint64_t entry, phoff, shoff;
  uint32_t flags;
  uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct Elf64Phdr {
  uint32_t type, flags;
  uint64_t offset, vaddr, paddr, filesz, memsz, align;
};
#pragma pack(pop)
static_assert(sizeof(Elf64Header) == 64 && sizeof(Elf64Phdr) == 56);

constexpr uint32_t PT_LOAD = 1, PT_INTERP = 3, PT_PHDR = 6, PT_DYNAMIC = 2;
constexpr uint16_t ET_EXEC = 2, ET_DYN = 3, EM_AARCH64 = 183;
constexpr uint64_t kStackSize = 8ull << 20;
// Where Linux puts a PIE on a 39-bit arm64 address space (2/3 of TASK_SIZE).
constexpr uint64_t kPieBase = 0x5555554000ull;

// A file the loader reads through.  The guest's own descriptor table is for the
// guest process; exec opens the image directly from the mounted tree.
class HostFile : public OpenFile {
 public:
  HostFile(int fd, std::string path, std::string host_path = {})
      : fd_(fd), path_(std::move(path)), host_path_(std::move(host_path)) {}
  ~HostFile() override {
    if (fd_ >= 0) ::close(fd_);
  }
  int64_t Read(void* buf, uint64_t count, uint64_t offset, bool) override {
    return ::pread(fd_, buf, count, static_cast<off_t>(offset));
  }
  int64_t Write(const void*, uint64_t, uint64_t, bool) override { return -EBADF; }
  int64_t Seek(int64_t offset, int whence) override { return ::lseek(fd_, offset, whence); }
  int64_t Stat(struct stat* out) override { return ::fstat(fd_, out); }
  int64_t Mmap(uint64_t addr, uint64_t len, uint32_t prot, uint32_t, uint64_t offset, uint64_t* out_addr) override {
    void* p = ::mmap(reinterpret_cast<void*>(addr), len, prot, MAP_PRIVATE, fd_, static_cast<off_t>(offset));
    if (p == MAP_FAILED) return -errno;
    *out_addr = reinterpret_cast<uint64_t>(p);
    return 0;
  }
  std::string Path() const override { return path_; }
  const std::string& HostPath() const { return host_path_; }

 private:
  int fd_ = -1;
  std::string path_;
  std::string host_path_;
};

struct LoadedElf {
  uint64_t bias = 0;
  uint64_t entry = 0;
  uint64_t phdr = 0;
  // Address of the ELF header as the Android linker expects it: ehdr - MIN(vaddr)
  // must equal the load bias, so this is bias + MIN(vaddr), not bias.
  uint64_t ehdr = 0;
  uint16_t phnum = 0;
  uint64_t end = 0;  // highest mapped address
  std::string host_path;
  std::string interpreter;
  std::string path;
};

uint32_t segment_prot(uint32_t flags) {
  uint32_t prot = 0;
  if (flags & 4) prot |= PROT_READ_;
  if (flags & 2) prot |= PROT_WRITE_;
  if (flags & 1) prot |= PROT_EXEC_;
  return prot;
}

// Opens a guest path for the loader.  Directories, synthetic files and missing
// paths all fail here: execve(2) wants a real image on disk.
int64_t open_image(const std::string& guest_path, std::shared_ptr<OpenFile>& out) {
  ResolvedPath resolved;
  int64_t e = ResolvePath(guest_path, true, resolved);
  if (e) return e;
  if (resolved.kind != ResolvedPath::Kind::Host) return -ENOEXEC_;
  if (resolved.is_dir) return -EACCES_;
  int fd = ::open(resolved.host.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -errno;
  out = std::make_shared<HostFile>(fd, resolved.guest, resolved.host);
  return 0;
}

int64_t load_elf(const std::string& path, uint64_t hint, LoadedElf& out) {
  std::shared_ptr<OpenFile> file;
  if (int64_t e = open_image(path, file)) {
    std::fprintf(stderr, "[phx] exec: cannot open %s: %s\n", path.c_str(), std::strerror(-e));
    return e;
  }
  Elf64Header eh{};
  if (file->Read(&eh, sizeof eh, 0, true) != static_cast<int64_t>(sizeof eh)) return -ENOEXEC_;
  if (std::memcmp(eh.ident, "\x7f" "ELF", 4) != 0 || eh.ident[4] != 2 || eh.ident[5] != 1) return -ENOEXEC_;
  if (eh.machine != EM_AARCH64 || (eh.type != ET_EXEC && eh.type != ET_DYN)) return -ENOEXEC_;
  if (eh.phentsize != sizeof(Elf64Phdr) || eh.phnum == 0 || eh.phnum > 128) return -ENOEXEC_;
  std::vector<Elf64Phdr> ph(eh.phnum);
  const int64_t bytes = static_cast<int64_t>(ph.size() * sizeof(Elf64Phdr));
  if (file->Read(ph.data(), static_cast<uint64_t>(bytes), eh.phoff, true) != bytes) return -ENOEXEC_;

  uint64_t lo = ~0ull, hi = 0, min_vaddr = ~0ull;
  for (auto& p : ph) {
    if (p.type == PT_INTERP) {
      std::string interp(static_cast<size_t>(p.filesz), '\0');
      file->Read(interp.data(), p.filesz, p.offset, true);
      out.interpreter = std::string(interp.c_str());
    }
    if (p.type != PT_LOAD) continue;
    lo = std::min(lo, vmm::PageDown(p.vaddr));
    min_vaddr = std::min(min_vaddr, p.vaddr);
    hi = std::max(hi, vmm::PageUp(p.vaddr + p.memsz));
  }
  if (lo >= hi) return -ENOEXEC_;

  auto& space = AddressSpace::Get();
  // Reserve the whole image, then place segments inside the reservation.  A
  // PIE (ET_DYN) goes wherever the allocator likes; a fixed image must land at
  // its link-time address.
  uint64_t bias = 0;
  if (eh.type == ET_DYN) {
    int64_t at = space.Mmap(hint, hi - lo, PROT_NONE_, MAP_PRIVATE_ | MAP_ANONYMOUS_, nullptr, 0);
    if (at < 0) return at;
    bias = static_cast<uint64_t>(at) - lo;
  } else {
    // A non-PIE image must run at its link-time address, and the arena is the
    // only place guest memory may live (the identity mapping depends on it).
    if (lo < space.ArenaBase() || hi > space.ArenaBase() + space.ArenaSize()) {
      std::fprintf(stderr,
                   "[phx] exec: %s is a fixed ET_EXEC linked at %#llx-%#llx, outside the guest arena "
                   "%#llx-%#llx: rebuild it with -static-pie, or pass a lower --arena-base\n",
                   path.c_str(), (unsigned long long)lo, (unsigned long long)hi,
                   (unsigned long long)space.ArenaBase(),
                   (unsigned long long)(space.ArenaBase() + space.ArenaSize()));
      return -ENOEXEC_;
    }
    int64_t at = space.Mmap(lo, hi - lo, PROT_NONE_, MAP_PRIVATE_ | MAP_ANONYMOUS_ | MAP_FIXED_, nullptr, 0);
    if (at < 0) return at;
  }

  for (auto& p : ph) {
    if (p.type != PT_LOAD || p.memsz == 0) continue;
    const uint32_t prot = segment_prot(p.flags);
    const uint64_t start = bias + p.vaddr;
    const uint64_t map_start = vmm::PageDown(start);
    const uint64_t file_end = start + p.filesz;
    const uint64_t mem_end = start + p.memsz;
    if (p.filesz) {
      const uint64_t length = vmm::PageUp(file_end) - map_start;
      const uint64_t offset = vmm::PageDown(p.offset);
      if ((p.offset - offset) != (start - map_start)) return -ENOEXEC_;
      // Writable while the tail of the last file page is cleared.
      int64_t r = space.Mmap(map_start, length, prot | PROT_WRITE_, MAP_PRIVATE_ | MAP_FIXED_, file, offset);
      if (r < 0) return r;
      if (mem_end > file_end && vmm::PageUp(file_end) > file_end) {
        // The part of the last file page past EOF that belongs to .bss.
        const uint64_t clear_end = std::min(vmm::PageUp(file_end), mem_end);
        vmm::Populate(file_end, clear_end - file_end);
        std::memset(reinterpret_cast<void*>(file_end), 0, static_cast<size_t>(clear_end - file_end));
      }
      if (!(prot & PROT_WRITE_)) space.Mprotect(map_start, length, prot);
    }
    // .bss: everything from the end of the file data to memsz.
    const uint64_t anon_start = p.filesz ? vmm::PageUp(file_end) : map_start;
    if (vmm::PageUp(mem_end) > anon_start) {
      int64_t r = space.Mmap(anon_start, vmm::PageUp(mem_end) - anon_start, prot,
                             MAP_PRIVATE_ | MAP_ANONYMOUS_ | MAP_FIXED_, nullptr, 0);
      if (r < 0) return r;
      vmm::NameRange(anon_start, vmm::PageUp(mem_end) - anon_start, "[anon:.bss]");
    }
  }

  out.bias = bias;
  out.ehdr = bias + min_vaddr;
  out.entry = bias + eh.entry;
  out.phnum = eh.phnum;
  out.end = bias + hi;
  out.path = file->Path();
  if (auto* hf = dynamic_cast<HostFile*>(file.get())) out.host_path = hf->HostPath();
  for (auto& p : ph)
    if (p.type == PT_PHDR) out.phdr = bias + p.vaddr;
  if (!out.phdr) {
    // No PT_PHDR: the program headers live inside the first PT_LOAD.
    for (auto& p : ph)
      if (p.type == PT_LOAD && eh.phoff >= p.offset && eh.phoff < p.offset + p.filesz)
        out.phdr = bias + p.vaddr + (eh.phoff - p.offset);
  }
  std::fprintf(stderr, "[phx] exec: loaded %s at %llx (entry %llx, phdr %llx, %u phdrs)\n", path.c_str(),
               (unsigned long long)bias, (unsigned long long)out.entry, (unsigned long long)out.phdr,
               (unsigned)eh.phnum);
  if (!out.interpreter.empty())
    std::fprintf(stderr, "[phx] exec: %s interpreter %s\n", path.c_str(), out.interpreter.c_str());
  return 0;
}


// ---------------------------------------------------------------------------
// Native-bridge hook patching.
//
// teto's guest bionic is built for the Digitalis native bridge: a few symbols
// in linker64 are compiled as `mov x3,#0; blr x3` placeholders that the bridge
// loader is expected to rewrite at load time.  We are the host, so we rewrite
// them into our svc #3 hostcall form (`adr x17,<name>; svc #3; ret`).
struct Elf64Shdr {
  uint32_t name, type;
  uint64_t flags, addr, offset, size;
  uint32_t link, info;
  uint64_t addralign, entsize;
};
struct Elf64Sym {
  uint32_t name;
  uint8_t info, other;
  uint16_t shndx;
  uint64_t value, size;
};

bool read_at(int fd, void* buf, size_t n, uint64_t off) {
  return ::pread(fd, buf, n, static_cast<off_t>(off)) == static_cast<ssize_t>(n);
}

bool dynsym_lookup(int fd, const Elf64Header& eh, const char* wanted, uint64_t* out) {
  if (!eh.shoff || eh.shnum == 0 || eh.shentsize != sizeof(Elf64Shdr)) return false;
  std::vector<Elf64Shdr> sh(eh.shnum);
  if (!read_at(fd, sh.data(), sh.size() * sizeof(Elf64Shdr), eh.shoff)) return false;
  for (auto& s : sh) {
    if (s.type != 11 /*SHT_DYNSYM*/ || s.entsize != sizeof(Elf64Sym) || s.link >= sh.size()) continue;
    const Elf64Shdr& str = sh[s.link];
    std::vector<Elf64Sym> syms(s.size / sizeof(Elf64Sym));
    std::vector<char> names(str.size + 1);
    if (!read_at(fd, syms.data(), s.size, s.offset)) continue;
    if (!read_at(fd, names.data(), str.size, str.offset)) continue;
    names[str.size] = 0;
    for (auto& sym : syms) {
      if (sym.name >= str.size) continue;
      if (std::strcmp(names.data() + sym.name, wanted) == 0 && sym.value != 0 && sym.shndx != 0) {
        *out = sym.value;
        return true;
      }
    }
  }
  return false;
}

uint64_t g_stub_page = 0;
uint64_t g_stub_used = 0;

uint64_t build_hostcall_stub(const char* name, uint64_t near_addr) {
  auto& space = AddressSpace::Get();
  if (!g_stub_page || (g_stub_page > near_addr ? g_stub_page - near_addr : near_addr - g_stub_page) > (96ull << 20)) {
    // The trampoline must sit within b-range of the patched site.
    uint64_t base = (near_addr + 0xFFFull) & ~0xFFFull;
    g_stub_page = 0;
    for (uint64_t off = 0x10000; off <= (32ull << 20) && !g_stub_page; off += 0x10000) {
      const uint64_t cand = base + off;
      if (space.AnyMapped(cand, 0x1000)) continue;
      // Executable: the guest fetches the trampoline natively through the
      // engine, so the range must carry PROT_EXEC or the engine reports a
      // MemoryFault on the first instruction after the svc.
      const int64_t p = space.Mmap(cand, 0x1000, PROT_READ_ | PROT_WRITE_ | PROT_EXEC_,
                                   MAP_PRIVATE_ | MAP_ANONYMOUS_ | MAP_FIXED_, nullptr, 0);
      if (p >= 0) g_stub_page = static_cast<uint64_t>(p);
    }
    if (!g_stub_page) return 0;
    g_stub_used = 0;
  }
  const size_t nlen = std::strlen(name) + 1;
  const uint64_t off = (g_stub_used + 15) & ~uint64_t(15);
  if (off + 16 + nlen > 0x1000) return 0;
  g_stub_used = off + ((16 + nlen + 15) & ~uint64_t(15));
  uint8_t* p = reinterpret_cast<uint8_t*>(g_stub_page + off);
  const int64_t adr_off = 12;  // name lives right after adr/svc/ret
  const uint32_t imm = static_cast<uint32_t>(adr_off);
  uint32_t adr = 0x10000000u | ((imm & 3u) << 29) | (((imm >> 2) & 0x7FFFFu) << 5) | 17u;
  uint32_t svc = 0xD4000061u;  // svc #3
  uint32_t ret = 0xD65F03C0u;
  std::memcpy(p + 0, &adr, 4);
  std::memcpy(p + 4, &svc, 4);
  std::memcpy(p + 8, &ret, 4);
  std::memcpy(p + 12, name, nlen);
  return g_stub_page + off;
}

// Rewrites the first instruction at `target` with a branch to a hostcall stub.
bool patch_hostcall_at(uint64_t target, const char* name) {
  uint64_t stub = build_hostcall_stub(name, target);
  if (!stub) return false;
  auto& space = AddressSpace::Get();
  const uint64_t page = target & ~0xFFFull;
  if (space.Mprotect(page, 0x1000, PROT_READ_ | PROT_WRITE_) < 0) {
    std::fprintf(stderr, "[phx] exec: cannot make %#llx writable for patching\n", (unsigned long long)page);
    return false;
  }
  const int64_t delta = static_cast<int64_t>(stub) - static_cast<int64_t>(target);
  uint32_t op;
  if ((delta & 3) == 0 && delta >= -(128ll << 20) && delta < (128ll << 20)) {
    op = 0x14000000u | (static_cast<uint32_t>(delta >> 2) & 0x03FFFFFFu);
  } else {
    // adr x16, stub ; br x16 (two instructions)
    const int64_t off = static_cast<int64_t>(stub) - static_cast<int64_t>(target);
    uint32_t adr = 0x10000000u | ((static_cast<uint32_t>(off) & 3u) << 29) |
                   (((static_cast<uint32_t>(off) >> 2) & 0x7FFFFu) << 5) | 16u;
    uint32_t br = 0xD61F0200u;
    std::memcpy(reinterpret_cast<void*>(target), &adr, 4);
    std::memcpy(reinterpret_cast<void*>(target + 4), &br, 4);
    space.Mprotect(page, 0x1000, PROT_READ_ | PROT_EXEC_);
    return true;
  }
  std::memcpy(reinterpret_cast<void*>(target), &op, 4);
  space.Mprotect(page, 0x1000, PROT_READ_ | PROT_EXEC_);
  return true;
}

const struct {
  const char* sym;
  const char* host;
} kBridgeHooks[] = {
    {"__native_bridge_config_static_tls", "phx.nb.config_static_tls"},
    {"__native_bridge_get_host_pthread", "phx.nb.get_host_pthread"},
};

void patch_bridge_hooks(const std::string& path, const LoadedElf& elf) {
  std::fprintf(stderr, "[phx] exec: bridge-hook scan on %s\n", path.c_str());
  int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    std::fprintf(stderr, "[phx] exec: cannot reopen %s to patch bridge hooks\n", path.c_str());
    return;
  }
  Elf64Header eh{};
  if (!read_at(fd, &eh, sizeof eh, 0)) {
    ::close(fd);
    return;
  }
  for (auto& hook : kBridgeHooks) {
    uint64_t value = 0;
    if (!dynsym_lookup(fd, eh, hook.sym, &value)) {
      std::fprintf(stderr, "[phx] exec: %s: bridge hook %s not found\n", path.c_str(), hook.sym);
      continue;
    }
    const uint64_t target = elf.bias + value;
    if (patch_hostcall_at(target, hook.host))
      std::fprintf(stderr, "[phx] exec: patched %s at %#llx -> %s\n", hook.sym,
                   (unsigned long long)target, hook.host);
  }
  ::close(fd);
}

// The program name the guest sees (argv[0] lives in Process::argv).
std::string g_program_path;
StartImage g_start;

}  // namespace

int64_t ExecProgram(GuestThread& thread, const std::string& path, const std::vector<std::string>& argv,
                    const std::vector<std::string>& envp, CpuContext& start) {
  // The thread is not touched beyond the entry state handed back: the caller
  // owns cpu and installs the result (see main.cpp and the execve path).
  (void)thread;
  auto& space = AddressSpace::Get();
  if (!space.ArenaSize()) return -ENOMEM_;
  // The stack sits at the top of the arena, like Linux's below TASK_SIZE.
  const uint64_t stack_top = space.ArenaBase() + space.ArenaSize() - (16ull << 20);
  int64_t stack = space.Mmap(stack_top - kStackSize, kStackSize, PROT_READ_ | PROT_WRITE_,
                             MAP_PRIVATE_ | MAP_ANONYMOUS_ | MAP_FIXED_, nullptr, 0);
  if (stack < 0) return stack;
  vmm::NameRange(static_cast<uint64_t>(stack), kStackSize, "[stack]");
  // Nothing anonymous may be handed out above the stack afterwards.
  vmm::LowerAllocationTop(static_cast<uint64_t>(stack));

  LoadedElf program;
  if (int64_t e = load_elf(path, kPieBase, program)) return e;
  LoadedElf interpreter;
  if (!program.interpreter.empty()) {
    if (int64_t e = load_elf(program.interpreter, 0, interpreter)) {
      std::fprintf(stderr, "[phx] exec: cannot load interpreter %s: %s\n", program.interpreter.c_str(),
                   std::strerror(-e));
      return e;
    }
  } else {
    // No PT_INTERP means a static image; bionic images are never static, so
    // this is worth a warning rather than an error.
    std::fprintf(stderr, "[phx] exec: %s has no PT_INTERP (static image?)\n", path.c_str());
  }
  vmm::SetBrkBase(program.end + vmm::kPageSize);
  // The image that carries the bridge placeholders is whichever one is the
  // Android linker: usually the interpreter, but running linker64 directly (it
  // has no PT_INTERP of its own) makes it the program.
  if (!program.interpreter.empty()) {
    patch_bridge_hooks(interpreter.host_path, interpreter);
  } else {
    patch_bridge_hooks(program.host_path, program);
  }

  // The guest vDSO. Bionic libc has DT_NEEDED linux-vdso.so.1 and the linker
  // refuses to link it when the soname is not already in the link map, so map
  // the prebuilt guest vDSO here and hand its base to the kernel-protocol
  // consumers through AT_SYSINFO_EHDR. The bundle ships the arm64 image; when
  // it is missing we fall back to 0 (libc then uses its syscall fallbacks).
  LoadedElf vdso;
  uint64_t vdso_base = 0;
  {
    const char* candidates[] = {
        "/system/lib64/arm64/libnative_bridge_vdso.so",
        "/system/lib64/libnative_bridge_vdso.so",
    };
    for (const char* candidate : candidates) {
      if (load_elf(candidate, 0, vdso) == 0) {
        vdso_base = vdso.ehdr;
        std::fprintf(stderr, "[phx] exec: vdso %s at %llx (bias %llx, phdr %llx)\n", candidate,
                     (unsigned long long)vdso_base, (unsigned long long)vdso.bias,
                     (unsigned long long)vdso.phdr);
        break;
      }
    }
  }

  // Strings and the random bytes at the very top, then the vectors.
  std::vector<uint8_t> blob;
  auto put_string = [&](const std::string& s) {
    const uint64_t offset = blob.size();
    blob.insert(blob.end(), s.begin(), s.end());
    blob.push_back(0);
    return offset;
  };
  const uint64_t execfn = put_string(program.path);
  std::vector<uint64_t> argv_offsets, envp_offsets;
  for (auto& a : argv) argv_offsets.push_back(put_string(a));
  for (auto& e : envp) envp_offsets.push_back(put_string(e));
  const uint64_t platform = put_string("aarch64");
  while (blob.size() % 16) blob.push_back(0);
  const uint64_t random = blob.size();
  blob.resize(blob.size() + 16);
  if (::getrandom(blob.data() + random, 16, 0) != 16) {
    // Never fail the exec over entropy; the bytes only seed libc's stack guard.
    for (size_t i = 0; i < 16; ++i) blob[random + i] = static_cast<uint8_t>(i * 37 + 11);
  }
  while (blob.size() % 16) blob.push_back(0);

  // The strings go below the very top, vectors below them: the kernel's own
  // layout (stack_top - argc/argv/envp/auxv - strings).
  const uint64_t blob_base = (stack_top - 64 - blob.size()) & ~15ull;
  auto at = [&](uint64_t offset) { return blob_base + offset; };

  const uint64_t hwcap = HWCAP_FP_ | HWCAP_ASIMD_ | HWCAP_EVTSTRM_ | HWCAP_AES_ | HWCAP_PMULL_ | HWCAP_SHA1_ |
                         HWCAP_SHA2_ | HWCAP_CRC32_;
  std::vector<uint64_t> auxv = {
      AT_PHDR_,         program.phdr,
      AT_PHENT_,        sizeof(Elf64Phdr),
      AT_PHNUM_,        program.phnum,
      AT_PAGESZ_,       vmm::kPageSize,
      AT_BASE_,         interpreter.bias,
      AT_FLAGS_,        0,
      AT_ENTRY_,        program.entry,
      AT_UID_,          0,
      AT_EUID_,         0,
      AT_GID_,          0,
      AT_EGID_,         0,
      AT_SECURE_,       0,
      AT_RANDOM_,       at(random),
      AT_HWCAP_,        hwcap,
      AT_HWCAP2_,       0,
      AT_CLKTCK_,       100,
      AT_MINSIGSTKSZ_,  5120,
      AT_EXECFN_,       at(execfn),
      AT_PLATFORM_,     at(platform),
      AT_SYSINFO_EHDR_, vdso_base ? vdso.ehdr : 0,
      AT_NULL_,         0,
  };

  std::vector<uint64_t> vectors;
  vectors.push_back(argv.size());
  for (uint64_t o : argv_offsets) vectors.push_back(at(o));
  vectors.push_back(0);
  for (uint64_t o : envp_offsets) vectors.push_back(at(o));
  vectors.push_back(0);
  vectors.insert(vectors.end(), auxv.begin(), auxv.end());
  // 16-byte aligned, as the ABI requires at a function entry point.
  const uint64_t sp = (blob_base - vectors.size() * 8) & ~15ull;

  if (!vmm::Populate(sp, stack_top - sp)) return -EFAULT_;
  if (!vmm::GuestWrite(blob_base, blob.data(), blob.size())) return -EFAULT_;
  if (!vmm::GuestWrite(sp, vectors.data(), vectors.size() * 8)) return -EFAULT_;

  // Process-wide startup record, for /proc/self/cmdline, getauxval and the
  // platform host functions.
  Process& process = Process::Get();
  g_program_path = program.path;
  process.program_name = program.path;
  process.argv = argv;
  process.envp = envp;
  // sysroot.cpp registers /proc/self/exe at SysrootSet() time, which happens
  // before the first exec; point it at the image that is now running (and move
  // it again on every later execve).
  AddSymlink("/proc/self/exe", program.path);

  start = CpuContext{};
  start.sp = sp;
  // A dynamic image starts in the linker, which then jumps to AT_ENTRY.
  start.pc = program.interpreter.empty() ? program.entry : interpreter.entry;

  g_start.entry = start.pc;
  g_start.sp = sp;
  g_start.stack_top = stack_top;
  g_start.pie_bias = program.bias;
  g_start.interpreter_bias = interpreter.bias;
  g_start.exec_path = program.path;
  g_start.interpreter_path = interpreter.path;
  g_start.vdso_base = vdso_base;
  g_start.vdso_path = vdso_base ? vdso.path : std::string();
  g_start.vdso_base = vdso_base;
  g_start.vdso_path = vdso_base ? vdso.path : std::string();
  g_start.auxv.clear();
  for (size_t i = 0; i + 1 < auxv.size(); i += 2) g_start.auxv.emplace_back(auxv[i], auxv[i + 1]);
  std::fprintf(stderr, "[phx] exec: %s entry %llx sp %llx (argc %zu envc %zu)\n", program.path.c_str(),
               (unsigned long long)start.pc, (unsigned long long)sp, argv.size(), envp.size());
  return 0;
}

const StartImage& StartImageInfo() { return g_start; }
const std::string& ProgramPath() { return g_program_path; }

}  // namespace phx
