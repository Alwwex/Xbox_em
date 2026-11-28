// xmem.dll: the console title memory manager (XMem*).
//
// The exact prototypes are only documented under NDA, so the implementation is
// driven by the public description of the API and by evidence from titles:
//
//  * XMemAlloc/XMemFree(+Default): general allocator with XALLOC_ATTRIBUTES.
//    The attribute encoding is not public; blocks get a generous alignment
//    (at least 64 bytes, up to 64 KiB for large blocks) so any requirement a
//    title can express is met.
//  * XMemVirtualAlloc: VirtualAlloc plus console flags (page size, CPU/GPU
//    visibility, "mappable" reservations). The argument layout is decoded
//    from the values (allocation type and protection are recognisable), and
//    the decoding is logged for the first calls.
//  * Physical pages (XMemAllocatePhysicalPages, XMemMapPhysicalPages[Scatter],
//    XMemFreePhysicalPages): emulated with a host shared-memory object whose
//    64 KiB pages can be mapped (and aliased) anywhere in mappable ranges.
//
// Every call whose decoding is a guess is logged with all arguments and the
// call site, so a run of a real title shows whether the guess was right.

#include <set>
#include <chrono>
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <format>
#include <map>
#include <mutex>
#include <vector>

#include "hle/discovery.h"
#include "hle/heap.h"
#include "hle/hle_util.h"
#include "platform/crash.h"
#include "platform/memory.h"

namespace xbem::hle {
namespace {

using namespace win;

// ------------------------------------------------------------- XMemAlloc

struct XMemBlock {
  uint64_t size = 0;
  uint64_t attributes = 0;
  uint64_t caller = 0;
};
std::mutex g_alloc_mutex;
std::map<uint64_t, XMemBlock> g_alloc_blocks;  // pointer -> block (validation, crash reports)

size_t alloc_alignment(SIZE_T size) {
  const uint64_t pow2 = std::bit_ceil(std::max<uint64_t>(size, 1));
  return static_cast<size_t>(std::clamp<uint64_t>(pow2, 64, 0x10000));
}

void* aligned_host_alloc(size_t size, size_t alignment) {
#if defined(_WIN32)
  return _aligned_malloc(size, alignment);
#else
  void* p = nullptr;
  return posix_memalign(&p, alignment, size) == 0 ? p : nullptr;
#endif
}

void aligned_host_free(void* p) {
#if defined(_WIN32)
  _aligned_free(p);
#else
  std::free(p);
#endif
}

void* xmem_alloc(SIZE_T size, uint64_t attributes, uint64_t caller) {
  void* p = aligned_host_alloc(std::max<SIZE_T>(size, 1), alloc_alignment(size));
  if (!p) {
    XBEM_WARN("xmem", "XMemAlloc({:#x}, attributes {:#x}) failed: out of host memory", size, attributes);
    return nullptr;
  }
  {
    std::lock_guard lock(g_alloc_mutex);
    g_alloc_blocks[reinterpret_cast<uint64_t>(p)] = XMemBlock{size, attributes, caller};
  }
  // Large blocks are what titles carve their own heaps and pools from.
  static std::atomic<int> logged{0};
  if (size >= 0x100000 && logged.fetch_add(1) < 32)
    XBEM_INFO("xmem", "XMemAlloc({:#x}, attributes {:#x}) from {} -> {}", size, attributes,
              describe_code_address(caller), p);
  return p;
}

void xmem_free(void* p, uint64_t attributes) {
  if (!p) return;
  {
    std::lock_guard lock(g_alloc_mutex);
    if (g_alloc_blocks.erase(reinterpret_cast<uint64_t>(p)) == 0) {
      XBEM_WARN("xmem", "XMemFree({}, attributes {:#x}): not allocated by XMemAlloc - ignored", p, attributes);
      return;
    }
  }
  aligned_host_free(p);
}

void* XBEM_GUEST_ABI hle_XMemAlloc(SIZE_T size, uint64_t attributes) {
  XBEM_LOG_CALL("xmem", "allocated", size, attributes);
  return xmem_alloc(size, attributes, XBEM_RETURN_ADDRESS());
}
void XBEM_GUEST_ABI hle_XMemFree(void* p, uint64_t attributes) { xmem_free(p, attributes); }
void* XBEM_GUEST_ABI hle_XMemAllocDefault(SIZE_T size, uint64_t attributes) {
  return xmem_alloc(size, attributes, XBEM_RETURN_ADDRESS());
}
void XBEM_GUEST_ABI hle_XMemFreeDefault(void* p, uint64_t attributes) { xmem_free(p, attributes); }

BOOL XBEM_GUEST_ABI hle_XMemIsToolsMemAvailable() { return FALSE; }  // retail-like: no extra devkit memory

HRESULT XBEM_GUEST_ABI hle_XMemGetWorkingSetStatistics(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
  XBEM_LOG_CALL("xmem", "E_NOTIMPL", a, b, c, d);
  return E_NOTIMPL;
}

// ------------------------------------------------------ XMemVirtualAlloc

bool looks_like_alloc_type(uint64_t v) {
  return v <= 0xFFFFFFFFull && (v & (MEM_COMMIT | MEM_RESERVE)) && (v & 0xFFF) == 0;
}

bool looks_like_protect(uint64_t v) {
  const uint32_t low = static_cast<uint32_t>(v & 0xFF);
  return v <= 0xFFFFFFFFull && low && (low & (low - 1)) == 0;
}

struct VirtualAllocArgs {
  bool ok = false;
  uint64_t address = 0, size = 0;
  uint32_t type = 0, protect = 0;
  int type_index = -1, protect_index = -1;
};

VirtualAllocArgs decode_virtual_alloc(const uint64_t* a, int n) {
  VirtualAllocArgs r;
  // (process, address, size, type, protect, ...) when the first argument is the
  // current-process pseudo handle, else (address, size, type, [flags,] protect).
  const bool process_first = a[0] == kCurrentProcessPseudo;
  for (int ti : {process_first ? 3 : 2, 1}) {
    if (ti >= n || !looks_like_alloc_type(a[ti])) continue;
    if (a[ti - 1] == 0 || a[ti - 1] > (1ull << 44)) continue;  // size
    // Protection: the next recognisable value, preferring one that grants access.
    int pi = -1;
    // The protection is a DWORD: the upper half of its register can be garbage.
    for (int k = ti + 1; k < n && k <= ti + 2; ++k)
      if (looks_like_protect(a[k] & 0xFFFFFFFF) && (pi < 0 || (a[pi] & 0xFF) == PAGE_NOACCESS)) pi = k;
    r.ok = true;
    r.type_index = ti;
    r.size = a[ti - 1];
    r.address = ti >= 2 ? a[ti - 2] : 0;
    r.type = static_cast<uint32_t>(a[ti]);
    r.protect_index = pi;
    r.protect = pi >= 0 ? static_cast<uint32_t>(a[pi] & 0xFFFFFFFF) : PAGE_READWRITE;
    return r;
  }
  return r;
}

// Host protection for console memory: accessible ranges become read/write
// (or RWX when executable), since GPU-only and read-only views of the console
// are all ordinary memory here.
uint32_t host_protect(uint32_t protect) {
  const uint32_t low = protect & 0xFF;
  if (low == PAGE_NOACCESS) return PAGE_NOACCESS;
  if (low & 0xF0) return PAGE_EXECUTE_READWRITE;
  return PAGE_READWRITE;
}

// GPU views. GTA VI reserves its 24 GiB of mappable memory twice, back to
// back: a CPU view (read/write) and a GPU view (protection 0x801: no CPU
// access, GPU visible) of the same size. It maps physical pages only into the
// CPU view and gives the GPU the address at the same offset in the GPU view
// (Bink's video frames: written by the CPU at 0x144f000000, sampled by the GPU
// at 0x1a4f000000), so the console mirrors CPU-view mappings into the GPU
// view. Here the GPU view is ordinary readable memory holding the same pages.
struct GpuView {
  uint64_t cpu = 0, size = 0, gpu = 0;
};
std::mutex g_views_mutex;
std::vector<GpuView> g_gpu_views;
uint64_t g_last_reserve = 0, g_last_reserve_size = 0;

void note_reservation(uint64_t base, uint64_t size, uint32_t protect) {
  std::lock_guard guard(g_views_mutex);
  if ((protect & 0xFF) == PAGE_NOACCESS && (protect & 0x800) && size == g_last_reserve_size &&
      base == g_last_reserve + g_last_reserve_size && size >= (1ull << 30)) {
    g_gpu_views.push_back({g_last_reserve, size, base});
    XBEM_INFO("xmem", "GPU view {:#x}-{:#x} mirrors the CPU view at {:#x}", base, base + size, g_last_reserve);
  }
  g_last_reserve = base;
  g_last_reserve_size = size;
}

// The GPU-view address of CPU-view address `va`, or 0.
uint64_t gpu_view_of(uint64_t va) {
  std::lock_guard guard(g_views_mutex);
  for (const GpuView& v : g_gpu_views)
    if (va >= v.cpu && va < v.cpu + v.size) return v.gpu + (va - v.cpu);
  return 0;
}

void* XBEM_GUEST_ABI hle_XMemVirtualAlloc(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                         uint64_t a5) {
  const uint64_t args[6] = {a0, a1, a2, a3, a4, a5};
  const uint64_t caller = XBEM_RETURN_ADDRESS();
  const VirtualAllocArgs d = decode_virtual_alloc(args, 6);
  static std::atomic<int> logged{0};
  const bool log = logged.fetch_add(1) < 8;
  if (!d.ok) {
    XBEM_WARN("xmem", "XMemVirtualAlloc({:#x}, {:#x}, {:#x}, {:#x}, {:#x}, {:#x}) from {}: unrecognised arguments -> NULL",
              a0, a1, a2, a3, a4, a5, describe_code_address(caller));
    set_last_error(ERROR_INVALID_PARAMETER);
    return nullptr;
  }
  void* p = virtual_alloc(reinterpret_cast<void*>(d.address), d.size, d.type, host_protect(d.protect), 0, caller);
  if (p) note_reservation(reinterpret_cast<uint64_t>(p), d.size, d.protect);
  if (log || !p) {
    XBEM_WARN("xmem",
              "XMemVirtualAlloc({:#x}, {:#x}, {:#x}, {:#x}, {:#x}, {:#x}) from {}: decoded address={:#x} size={:#x} "
              "type={:#x} (arg {}) protect={:#x} (arg {}) -> {}",
              a0, a1, a2, a3, a4, a5, describe_code_address(caller), d.address, d.size, d.type, d.type_index,
              d.protect, d.protect_index, p);
  }
  return p;
}

SIZE_T XBEM_GUEST_ABI hle_XMemVirtualQuery(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
  XBEM_LOG_CALL("xmem", "decoded as VirtualQuery", a0, a1, a2, a3);
  // (address, MEMORY_BASIC_INFORMATION*, length) or (process, address, mbi, length).
  if (a2 >= 48 && a2 < 0x10000) return virtual_query(reinterpret_cast<void*>(a0), reinterpret_cast<uint8_t*>(a1), a2);
  if (a3 >= 48 && a3 < 0x10000) return virtual_query(reinterpret_cast<void*>(a1), reinterpret_cast<uint8_t*>(a2), a3);
  set_last_error(ERROR_INVALID_PARAMETER);
  return 0;
}

// --------------------------------------------------------- physical pages

constexpr uint64_t kPhysPageSize = 0x10000;       // 64 KiB physical pages
constexpr uint64_t kPhysMemorySize = 64ull << 30;  // sparse backing object
constexpr uint64_t kPfnBase = 0x100;              // the first page handed out is page 0x100 (never 0)
// Page frame numbers are in 4 KiB units, as on Windows: a 64 KiB page's PFN is
// its physical address >> 12, a multiple of 16. Titles rely on it: GTA VI
// builds the page array of its shader pool's scatter mapping as
// `pfn & ~0xF` (the frame rounded down to 64 KiB). Numbering 64 KiB pages
// 1, 2, 3... made that put 16 pages on one, and every shader in the pool
// overwrote the previous one.
constexpr uint64_t kFramesPerPage = kPhysPageSize / 0x1000;
constexpr uint64_t pfn_of_page(uint64_t page) { return (kPfnBase + page) * kFramesPerPage; }
constexpr uint64_t page_of_pfn(uint64_t pfn) { return pfn / kFramesPerPage - kPfnBase; }

struct PageState {
  bool allocated = false;
  std::vector<uint64_t> vas;  // where the page is mapped now (64 KiB aligned)
  // The last DirectStorage request that wrote the page (for crash reports).
  const char* written_by = nullptr;
  uint64_t written_offset = 0, written_virtual = 0;
  uint32_t written_how = 0;
  // For crash reports: when (ms of the run) the page was allocated and last
  // mapped (and by which code), and the last file read into a virtual
  // address it is mapped at.
  uint32_t alloc_ms = 0, map_ms = 0, io_ms = 0;
  uint64_t map_caller = 0, map_va = 0;
  const char* io_file = nullptr;
  uint64_t io_offset = 0, io_va = 0, io_size = 0;
};

uint32_t run_ms() {
  static const auto start = std::chrono::steady_clock::now();
  return static_cast<uint32_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
}

// What the title does with its physical pages that may lose data: a page
// mapped where another one was (without an unmap), mapped at a second address,
// freed while still mapped, mapped while not allocated, free calls with pages
// that are not allocated (nothing is freed then).
struct PhysEvents {
  uint64_t remaps = 0, aliases = 0, freed_mapped = 0, unallocated_maps = 0, bad_frees = 0;
};

struct PhysicalMemory {
  std::mutex mutex;
  intptr_t handle = -1;
  bool init_done = false;
  uint64_t next_page = 0;
  std::vector<uint64_t> free_pages;
  uint64_t in_use = 0;
  std::vector<PageState> pages;                  // by page index (page_of_pfn)
  std::unordered_map<uint64_t, uint64_t> va_pfn;  // mapped 64 KiB page -> pfn
  PhysEvents events;

  bool init() {
    if (!init_done) {
      init_done = true;
      handle = platform::create_shared_memory(kPhysMemorySize);
      if (handle < 0) XBEM_ERROR("xmem", "cannot create the physical memory object - physical page APIs will fail");
    }
    return handle >= 0;
  }
  // A PFN names the 64 KiB page holding that 4 KiB frame.
  bool valid(uint64_t pfn) const { return pfn >= pfn_of_page(0) && page_of_pfn(pfn) < next_page; }
  PageState& state(uint64_t pfn) { return pages[page_of_pfn(pfn)]; }
};

PhysicalMemory g_phys;

}  // namespace

void note_physical_write(uint64_t pfn, const char* file, uint64_t offset, uint64_t virt, uint32_t how) {
  std::lock_guard lock(g_phys.mutex);
  if (!g_phys.valid(pfn)) return;
  PageState& st = g_phys.state(pfn);
  st.written_by = file;
  st.written_offset = offset;
  st.written_virtual = virt;
  st.written_how = how;
}

void note_io_write(uint64_t va, uint64_t size, const char* file, uint64_t offset) {
  if (!size) return;
  std::lock_guard lock(g_phys.mutex);
  static std::set<std::string> names;  // kept for the reports
  file = names.emplace(file).first->c_str();
  const uint32_t now = run_ms();
  for (uint64_t at = va & ~(kPhysPageSize - 1); at < va + size; at += kPhysPageSize) {
    auto it = g_phys.va_pfn.find(at);
    if (it == g_phys.va_pfn.end() || !g_phys.valid(it->second)) continue;
    PageState& st = g_phys.state(it->second);
    st.io_file = file;
    st.io_offset = offset + (at > va ? at - va : 0);
    st.io_ms = now;
    st.io_va = va;
    st.io_size = size;
  }
}

bool write_physical_page(uint64_t pfn, uint64_t offset, const void* data, size_t size) {
  intptr_t handle;
  uint64_t at;
  {
    // The check under the lock, the write after it: DirectStorage writes
    // from several threads at once (a page freed meanwhile is the title's
    // race, as on the console).
    std::lock_guard lock(g_phys.mutex);
    if (g_phys.handle < 0 || !g_phys.valid(pfn) || !g_phys.state(pfn).allocated || offset + size > kPhysPageSize)
      return false;
    handle = g_phys.handle;
    at = page_of_pfn(pfn) * kPhysPageSize + offset;
  }
  return platform::write_shared(handle, at, data, size);
}

namespace {

// The first 16 events of a kind are logged, then every power of two.
bool log_event(uint64_t n) { return n <= 16 || (n & (n - 1)) == 0; }

bool readable_u64(uint64_t address, uint64_t& value) {
  return address >= 0x10000 && address < 0x800000000000ull && platform::safe_read(address, &value, 8);
}

bool plausible_count(uint64_t v) { return v >= 1 && v <= (1ull << 24); }

bool plausible_pointer(uint64_t v) { return v >= 0x10000 && v < 0x800000000000ull; }

// Finds (pointer to page count, page array) among the arguments.
bool find_count_ptr_and_array(const uint64_t* a, int n, int& index, uint64_t& count, int from = 0) {
  for (int i = from; i + 1 < n; ++i) {
    uint64_t v;
    if (!readable_u64(a[i], v)) continue;
    if (!plausible_count(v)) v &= 0xFFFFFFFF;  // ULONG count followed by unrelated data
    if (!plausible_count(v) || a[i + 1] < 0x10000) continue;
    index = i;
    count = v;
    return true;
  }
  return false;
}

// For the log: how a page array (or address array) is laid out - its first
// entries, how many distinct values, the longest run of one value, and the
// step between neighbours when it is constant.
std::string summarize_array(const uint64_t* a, uint64_t count) {
  if (!a || !count) return "-";
  std::string out = "[";
  for (uint64_t k = 0; k < count && k < 6; ++k) out += std::format("{}{:#x}", k ? " " : "", a[k]);
  if (count > 6) out += " ...";
  out += "]";
  std::unordered_map<uint64_t, uint32_t> seen;
  uint64_t longest = 1, run = 1, min = a[0], max = a[0];
  bool constant_step = count > 1;
  const uint64_t step = count > 1 ? a[1] - a[0] : 0;
  for (uint64_t k = 0; k < count; ++k) {
    ++seen[a[k]];
    min = std::min(min, a[k]);
    max = std::max(max, a[k]);
    if (k) {
      run = a[k] == a[k - 1] ? run + 1 : 1;
      longest = std::max(longest, run);
      constant_step &= a[k] - a[k - 1] == step;
    }
  }
  out += std::format(" {} distinct, longest run {}, {:#x}..{:#x}", seen.size(), longest, min, max);
  if (constant_step) out += std::format(", step {:#x}", step);
  return out;
}

int32_t XBEM_GUEST_ABI hle_XMemAllocatePhysicalPages(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                                     uint64_t a4) {
  const uint64_t args[5] = {a0, a1, a2, a3, a4};
  const uint64_t caller = XBEM_RETURN_ADDRESS();
  int i = -1;
  uint64_t count = 0;
  if (!find_count_ptr_and_array(args, 5, i, count)) {
    XBEM_WARN("xmem", "XMemAllocatePhysicalPages({:#x}, {:#x}, {:#x}, {:#x}, {:#x}) from {}: unrecognised arguments",
              a0, a1, a2, a3, a4, describe_code_address(caller));
    set_last_error(ERROR_INVALID_PARAMETER);
    return success_value_for_caller(caller) == 0 ? E_INVALIDARG : FALSE;
  }
  auto* pages = reinterpret_cast<uint64_t*>(args[i + 1]);
  uint64_t reused = 0, total = 0;
  {
    std::lock_guard lock(g_phys.mutex);
    if (!g_phys.init()) return success_value_for_caller(caller) == 0 ? E_OUTOFMEMORY : FALSE;
    for (uint64_t k = 0; k < count; ++k) {
      uint64_t page;
      if (!g_phys.free_pages.empty()) {
        page = g_phys.free_pages.back();
        g_phys.free_pages.pop_back();
        ++reused;
      } else {
        page = g_phys.next_page++;
        g_phys.pages.emplace_back();
      }
      g_phys.pages[page].allocated = true;
      g_phys.pages[page].alloc_ms = run_ms();
      pages[k] = pfn_of_page(page);
      ++g_phys.in_use;
    }
    total = g_phys.in_use;
  }
  const int32_t ok = success_value_for_caller(caller);
  static std::atomic<uint64_t> calls{0};
  if (log_event(calls.fetch_add(1) + 1))
    XBEM_WARN("xmem",
              "XMemAllocatePhysicalPages({:#x}, {:#x}, {:#x}, {:#x}, {:#x}) from {}: {} x 64K pages (count arg {}), "
              "pages {}, {} reused; {} in use -> {}",
              a0, a1, a2, a3, a4, describe_code_address(caller), count, i, summarize_array(pages, count), reused,
              total, ok == 0 ? "S_OK" : "TRUE");
  return ok;
}

// True when the first `count` entries of `pages` are all allocated pages.
bool all_allocated(const uint64_t* pages, uint64_t count) {
  for (uint64_t k = 0; k < count; ++k) {
    uint64_t pfn;
    if (!platform::safe_read(reinterpret_cast<uint64_t>(pages + k), &pfn, 8) || !g_phys.valid(pfn) ||
        !g_phys.state(pfn).allocated)
      return false;
  }
  return true;
}

// XMemFreePhysicalPages: like the allocation, (flags, pointer to the count,
// page array), or (count, page array). A layout is only taken when all the
// pages it names are allocated: freeing pages the title still uses would give
// them to another allocation, which then overwrites the first one's data.
int32_t XBEM_GUEST_ABI hle_XMemFreePhysicalPages(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
  const uint64_t args[4] = {a0, a1, a2, a3};
  const uint64_t caller = XBEM_RETURN_ADDRESS();
  const uint64_t* pages = nullptr;
  uint64_t count = 0;
  const char* layout = "unrecognised arguments";
  uint64_t freed = 0, freed_mapped = 0;
  {
    std::lock_guard lock(g_phys.mutex);
    for (int i = 0; i + 1 < 4 && !pages; ++i) {  // pointer to the count
      int at = -1;
      uint64_t n = 0;
      if (!find_count_ptr_and_array(args, 4, at, n, i) || at != i) continue;
      if (all_allocated(reinterpret_cast<const uint64_t*>(args[i + 1]), n)) {
        pages = reinterpret_cast<const uint64_t*>(args[i + 1]);
        count = n;
        layout = i == 0 ? "(&count, pages)" : "(flags, &count, pages)";
      }
    }
    for (int i = 0; i + 1 < 4 && !pages; ++i) {  // the count itself
      if (!plausible_count(args[i]) || !plausible_pointer(args[i + 1])) continue;
      if (all_allocated(reinterpret_cast<const uint64_t*>(args[i + 1]), args[i])) {
        pages = reinterpret_cast<const uint64_t*>(args[i + 1]);
        count = args[i];
        layout = "(count, pages)";
      }
    }
    if (!pages) {
      ++g_phys.events.bad_frees;
    } else {
      for (uint64_t k = 0; k < count; ++k) {
        const uint64_t pfn = pages[k];
        PageState& st = g_phys.state(pfn);
        if (!st.allocated) continue;  // listed twice
        if (!st.vas.empty()) ++freed_mapped;
        st.allocated = false;
        // The contents go (a freed page reads as zero when allocated again);
        // where it is still mapped, the title sees that too.
        platform::discard_shared(g_phys.handle, page_of_pfn(pfn) * kPhysPageSize, kPhysPageSize);
        g_phys.free_pages.push_back(page_of_pfn(pfn));
        --g_phys.in_use;
        ++freed;
      }
      g_phys.events.freed_mapped += freed_mapped;
    }
  }
  static std::atomic<uint64_t> calls{0};
  const uint64_t n = calls.fetch_add(1) + 1;
  if (log_event(n) || !pages || freed_mapped)
    XBEM_WARN("xmem", "XMemFreePhysicalPages({:#x}, {:#x}, {:#x}, {:#x}) from {}: {}{}", a0, a1, a2, a3,
              describe_code_address(caller), pages ? std::format("{} {} pages freed", layout, freed)
                                                   : std::string("no layout names allocated pages - nothing freed"),
              freed_mapped ? std::format(", {} of them still mapped", freed_mapped) : std::string());
  return success_value_for_caller(caller);
}

void forget_mapping(uint64_t va, uint64_t pfn) {
  if (!g_phys.valid(pfn)) return;
  auto& vas = g_phys.state(pfn).vas;
  vas.erase(std::remove(vas.begin(), vas.end(), va), vas.end());
}

// Maps physical page `pfn` at `va` (64 KiB aligned) and records it. Called
// with the mutex held.
bool map_page(uint64_t va, uint64_t frame, uint64_t caller) {
  if (!g_phys.valid(frame)) {
    // A frame number no allocation handed out (GTA VI's streaming passes a
    // few in large scatter batches). Plain memory keeps the address usable -
    // streaming reads into it must not fail - instead of failing the batch.
    static std::atomic<uint64_t> invalid{0};
    const uint64_t n = invalid.fetch_add(1) + 1;
    if (n <= 8 || std::has_single_bit(n))
      XBEM_WARN("xmem", "maps frame {:#x} at {:#x}: no such physical page - plain memory there instead (#{}, from {})",
                frame, va, n, describe_code_address(caller));
    if (auto it = g_phys.va_pfn.find(va); it != g_phys.va_pfn.end()) {
      forget_mapping(va, it->second);
      g_phys.va_pfn.erase(it);
    }
    return platform::remap_anonymous(va, kPhysPageSize, platform::Prot::RW);
  }
  // A frame inside a 64 KiB page maps the whole page (mappings are 64 KiB).
  const uint64_t pfn = frame & ~(kFramesPerPage - 1);
  static uint64_t unaligned = 0;
  if (pfn != frame && log_event(++unaligned))
    XBEM_WARN("xmem", "maps frame {:#x} at {:#x}: not the first 4 KiB frame of its 64 KiB page - mapped page {:#x} (#{})",
              frame, va, pfn, unaligned);
  PageState& st = g_phys.state(pfn);
  if (!st.allocated && log_event(++g_phys.events.unallocated_maps))
    XBEM_WARN("xmem", "maps page {:#x} at {:#x}, but it is not allocated (freed?) - from {} (#{})", pfn, va,
              describe_code_address(caller), g_phys.events.unallocated_maps);
  auto it = g_phys.va_pfn.find(va);
  if (it != g_phys.va_pfn.end() && it->second != pfn) {
    if (log_event(++g_phys.events.remaps))
      XBEM_WARN("xmem", "maps page {:#x} at {:#x}, where page {:#x} was mapped (no unmap) - from {} (#{})", pfn, va,
                it->second, describe_code_address(caller), g_phys.events.remaps);
    forget_mapping(va, it->second);
  }
  const bool here = std::find(st.vas.begin(), st.vas.end(), va) != st.vas.end();
  if (!here && !st.vas.empty() && log_event(++g_phys.events.aliases))
    XBEM_WARN("xmem", "maps page {:#x} at {:#x} while it is also mapped at {:#x} ({} other views) - from {} (#{})", pfn,
              va, st.vas.front(), st.vas.size(), describe_code_address(caller), g_phys.events.aliases);
  if (!platform::map_shared(va, kPhysPageSize, platform::Prot::RW, g_phys.handle, page_of_pfn(pfn) * kPhysPageSize))
    return false;
  if (const uint64_t gpu = gpu_view_of(va))
    platform::map_shared(gpu, kPhysPageSize, platform::Prot::RW, g_phys.handle, page_of_pfn(pfn) * kPhysPageSize);
  g_phys.va_pfn[va] = pfn;
  if (!here) st.vas.push_back(va);
  st.map_ms = run_ms();
  st.map_caller = caller;
  st.map_va = va;
  return true;
}

bool unmap_page(uint64_t va) {
  if (auto it = g_phys.va_pfn.find(va); it != g_phys.va_pfn.end()) {
    forget_mapping(va, it->second);
    g_phys.va_pfn.erase(it);
  }
  if (const uint64_t gpu = gpu_view_of(va)) platform::remap_anonymous(gpu, kPhysPageSize, platform::Prot::None);
  return platform::remap_anonymous(va, kPhysPageSize, platform::Prot::None);
}

// PVOID XMemMapPhysicalPages(PVOID VirtualAddress, SIZE_T NumberOfPages, <page array>, ...)
void* XBEM_GUEST_ABI hle_XMemMapPhysicalPages(uint64_t va, uint64_t count, uint64_t a2, uint64_t a3, uint64_t a4) {
  const uint64_t caller = XBEM_RETURN_ADDRESS();
  // The page array is the third argument (the title passes it there); NULL
  // unmaps. Later registers hold unrelated values.
  const uint64_t* pages = plausible_pointer(a2) ? reinterpret_cast<const uint64_t*>(a2) : nullptr;
  bool ok = va != 0 && plausible_count(count) && (va % kPhysPageSize) == 0;
  if (ok) {
    std::lock_guard lock(g_phys.mutex);
    for (uint64_t k = 0; k < count && ok; ++k) {
      const uint64_t page_va = va + k * kPhysPageSize;
      // A 0 entry unmaps its page, as in MapUserPhysicalPages.
      ok = pages && pages[k] ? map_page(page_va, pages[k], caller) : unmap_page(page_va);
    }
  }
  platform::refresh_watchpoint_views();  // a new mapping replaced the protection of watched pages
  static std::atomic<uint64_t> calls{0};
  const uint64_t n = calls.fetch_add(1) + 1;
  if (log_event(n) || !ok)
    XBEM_WARN("xmem", "XMemMapPhysicalPages({:#x}, {:#x}, {:#x}, {:#x}, {:#x}) from {} -> {} (call {}){}", va, count, a2,
              a3, a4, describe_code_address(caller), ok ? (pages ? "mapped" : "unmapped") : "FAILED", n,
              pages && plausible_count(count) ? "; pages " + summarize_array(pages, count) : std::string());
  if (!ok) {
    set_last_error(ERROR_INVALID_PARAMETER);
    return nullptr;
  }
  return reinterpret_cast<void*>(va);
}

// Maps one physical page at each of an array of virtual addresses.
int32_t XBEM_GUEST_ABI hle_XMemMapPhysicalPagesScatter(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
  const uint64_t caller = XBEM_RETURN_ADDRESS();
  bool ok = false;
  // (PVOID* VirtualAddresses, count, page array) as in MapUserPhysicalPagesScatter.
  if (a0 >= 0x10000 && plausible_count(a1)) {
    const auto* vas = reinterpret_cast<const uint64_t*>(a0);
    const auto* pages = a2 >= 0x10000 ? reinterpret_cast<const uint64_t*>(a2) : nullptr;
    std::lock_guard lock(g_phys.mutex);
    ok = true;
    // Every entry is mapped even when one fails (stopping left the rest of
    // the batch unmapped - streaming reads into it failed).
    for (uint64_t k = 0; k < a1; ++k)
      // A 0 entry unmaps its address (MapUserPhysicalPagesScatter): GTA VI
      // maps a few pages, then unmaps them with the same addresses and zeros
      // and asserts (int3) that it worked.
      ok = ((vas[k] % kPhysPageSize) == 0 &&
            (pages && pages[k] ? map_page(vas[k], pages[k], caller) : unmap_page(vas[k]))) && ok;
  }
  platform::refresh_watchpoint_views();
  static std::atomic<uint64_t> calls{0};
  const uint64_t n = calls.fetch_add(1) + 1;
  const bool arrays = a0 >= 0x10000 && plausible_count(a1);
  if (log_event(n) || !ok)
    XBEM_WARN("xmem", "XMemMapPhysicalPagesScatter({:#x}, {:#x}, {:#x}, {:#x}) from {} -> {} (call {}){}{}", a0, a1, a2,
              a3, describe_code_address(caller), ok ? "mapped" : "FAILED", n,
              arrays ? "; addresses " + summarize_array(reinterpret_cast<const uint64_t*>(a0), a1) : std::string(),
              arrays && a2 >= 0x10000 ? "; pages " + summarize_array(reinterpret_cast<const uint64_t*>(a2), a1)
                                      : std::string());
  return ok ? success_value_for_caller(caller) : (success_value_for_caller(caller) == 0 ? E_INVALIDARG : FALSE);
}

int32_t XBEM_GUEST_ABI hle_XMemTransferMemory(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
  XBEM_LOG_CALL("xmem", "not implemented (0)", a0, a1, a2, a3);
  return 0;
}

}  // namespace

int physical_views(uint64_t address, uint64_t* out, int max, bool may_block) {
  std::unique_lock lock(g_phys.mutex, std::defer_lock);
  if (may_block) lock.lock();
  else if (!lock.try_lock()) return -1;
  const uint64_t va = address & ~(kPhysPageSize - 1);
  auto it = g_phys.va_pfn.find(va);
  if (it == g_phys.va_pfn.end() || !g_phys.valid(it->second)) return 0;
  int n = 0;
  for (uint64_t v : g_phys.state(it->second).vas)
    if (n < max) out[n++] = v + (address - va);
  return n;
}

void check_gpu_write(uint64_t va, uint64_t size, const char* what) {
  static const bool on = std::getenv("XBEM_CHECK_GPU_WRITES") != nullptr;
  if (!on || !size) return;
  static std::atomic<uint64_t> hits{0}, checked{0};
  ++checked;
  for (uint64_t at = va & ~(kPhysPageSize - 1); at < va + size; at += kPhysPageSize) {
    if (at >= 0x1000000000ull && at < 0x1600000000ull) continue;  // a write in the heap range itself
    uint64_t views[8];
    const int n = physical_views(at, views, 8, true);
    for (int i = 0; i < n; ++i)
      if (views[i] >= 0x1000000000ull && views[i] < 0x1600000000ull) {
        const uint64_t h = hits.fetch_add(1) + 1;
        if (h <= 32 || std::has_single_bit(h))
          XBEM_WARN("xmem", "{} writes {:#x} bytes at {:#x}: its page is also the CPU heap's {:#x} (#{}, {} writes checked)",
                    what, size, va, views[i] & ~(kPhysPageSize - 1), h, checked.load());
        return;
      }
  }
}

bool describe_physical_page(uint64_t address, char* out, size_t out_size) {
  std::unique_lock lock(g_phys.mutex, std::try_to_lock);  // may run in a signal handler: never block
  if (!lock.owns_lock()) return false;
  const uint64_t va = address & ~(kPhysPageSize - 1);
  auto it = g_phys.va_pfn.find(va);
  if (it == g_phys.va_pfn.end() || !g_phys.valid(it->second)) return false;
  const PageState& st = g_phys.state(it->second);
  size_t used = static_cast<size_t>(std::snprintf(out, out_size, "physical page %#llx%s, mapped at %zu address(es)",
                                                  static_cast<unsigned long long>(it->second),
                                                  st.allocated ? "" : " (freed)", st.vas.size()));
  for (size_t k = 0; k < st.vas.size() && k < 4 && used + 24 < out_size; ++k)
    used += static_cast<size_t>(std::snprintf(out + used, out_size - used, "%s%#llx", k ? ", " : ": ",
                                              static_cast<unsigned long long>(st.vas[k] + (address - va))));
  if (used + 96 < out_size)
    used += static_cast<size_t>(std::snprintf(out + used, out_size - used,
                                              "; allocated at %u ms, last mapped at %u ms (at %#llx by %#llx), now %u ms",
                                              st.alloc_ms, st.map_ms, static_cast<unsigned long long>(st.map_va),
                                              static_cast<unsigned long long>(st.map_caller), run_ms()));
  if (st.io_file && used + 96 < out_size)
    used += static_cast<size_t>(std::snprintf(out + used, out_size - used,
                                              "; last file read into it: %s at %#llx (%#llx bytes to %#llx) at %u ms",
                                              st.io_file, static_cast<unsigned long long>(st.io_offset),
                                              static_cast<unsigned long long>(st.io_size),
                                              static_cast<unsigned long long>(st.io_va), st.io_ms));
  static const char* const kHow[] = {"inflated", "copied", "from a decoded chunk (piece inside it)", "zeros (format not decoded)"};
  if (st.written_by && used + 64 < out_size)
    std::snprintf(out + used, out_size - used, "; last DirectStorage write: %s at %#llx (virtual %#llx), %s",
                  st.written_by, static_cast<unsigned long long>(st.written_offset),
                  static_cast<unsigned long long>(st.written_virtual), kHow[st.written_how & 3]);
  return true;
}

bool describe_xmem_allocation(uint64_t address, char* out, size_t out_size) {
  std::unique_lock lock(g_alloc_mutex, std::try_to_lock);  // may run in a signal handler: never block
  if (!lock.owns_lock()) return false;
  auto it = g_alloc_blocks.upper_bound(address);
  if (it == g_alloc_blocks.begin()) return false;
  --it;
  if (address >= it->first + std::max<uint64_t>(it->second.size, 1)) return false;
  std::snprintf(out, out_size, "XMemAlloc block %#llx+%#llx (attributes %#llx, by %#llx)",
                static_cast<unsigned long long>(it->first), static_cast<unsigned long long>(it->second.size),
                static_cast<unsigned long long>(it->second.attributes),
                static_cast<unsigned long long>(it->second.caller));
  return true;
}

ModuleDef make_xmem_module() {
  ModuleDef m;
  m.name = "xmem.dll";
  m.description = "Console memory manager: XMemAlloc, XMemVirtualAlloc, emulated physical pages";
  m.exports = {
      XBEM_HLE(XMemAlloc),
      XBEM_HLE(XMemFree),
      XBEM_HLE(XMemAllocDefault),
      XBEM_HLE(XMemFreeDefault),
      XBEM_HLE(XMemIsToolsMemAvailable),
      XBEM_HLE_STUB(XMemGetWorkingSetStatistics),
      XBEM_HLE(XMemVirtualAlloc),
      XBEM_HLE(XMemVirtualQuery),
      XBEM_HLE(XMemAllocatePhysicalPages),
      XBEM_HLE(XMemFreePhysicalPages),
      XBEM_HLE(XMemMapPhysicalPages),
      XBEM_HLE(XMemMapPhysicalPagesScatter),
      XBEM_HLE_STUB(XMemTransferMemory),
  };
  return m;
}

}  // namespace xbem::hle
