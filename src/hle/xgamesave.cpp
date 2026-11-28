// XGameSave: the GDK save-game family {704c3f58-e629-4cc2-b197-30511b996fe2},
// interface {1bfff3af-f14a-40a3-8e35-9ada906593f9}, bound through
// QueryApiImpl (xgameruntime.cpp). Containers are directories and blobs files
// on the host, so settings and progress survive between runs:
//   $XBEM_SAVE_DIR (default ~/.local/share/xbem/saves) / <configuration id> /
//   <container> / <blob>
// with every name percent-encoded (letters, digits, '-' and '_' stay). An
// update is applied when it is submitted, each blob written to a temporary
// file and renamed.
//
// The slots follow the order of XGameSave.h, verified against GTA VI's
// wrappers (argument counts and types of slots 4-6, 8, 9, 11-14, 16, 17,
// 19-25, 28, 29; slot 4 is called as InitializeProviderAsync(user,
// configuration id, false, &async)):
//    3 InitializeProvider  4/5 InitializeProvider{Async,Result}
//    6 CloseProvider  7 GetRemainingQuota  8/9 GetRemainingQuota{Async,Result}
//   10 DeleteContainer  11/12 DeleteContainer{Async,Result}
//   13 GetContainerInfo  14 EnumerateContainerInfo
//   15 EnumerateContainerInfoByName  16 CreateContainer  17 CloseContainer
//   18 EnumerateBlobInfo  19 EnumerateBlobInfoByName  20 ReadBlobData
//   21/22 ReadBlobData{Async,Result}  23 CreateUpdate  24 CloseUpdate
//   25 SubmitBlobWrite  26 SubmitBlobDelete  27 SubmitUpdate
//   28/29 SubmitUpdate{Async,Result}

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "hle/discovery.h"
#include "hle/hle_util.h"
#include "hle/xasync.h"

namespace xbem::hle {
namespace {

using namespace win;
namespace fs = std::filesystem;

constexpr HRESULT E_GS_INVALID_CONTAINER_NAME = static_cast<HRESULT>(0x80830001);
constexpr HRESULT E_GS_PROVIDED_BUFFER_TOO_SMALL = static_cast<HRESULT>(0x80830007);
constexpr HRESULT E_GS_BLOB_NOT_FOUND = static_cast<HRESULT>(0x80830008);
constexpr HRESULT E_GS_OUT_OF_LOCAL_STORAGE = static_cast<HRESULT>(0x80830003);

constexpr int64_t kQuota = 256ll << 20;  // a console title's usual 256 MiB

// Public structures (XGameSave.h).
struct BlobInfo {
  const char* name;
  uint32_t size;
};
struct Blob {
  BlobInfo info;
  uint8_t* data;
};
struct ContainerInfo {
  const char* name;
  const char* display_name;
  uint32_t blob_count;
  uint64_t total_size;
  int64_t last_modified;  // time_t
  bool needs_sync;
};
static_assert(sizeof(BlobInfo) == 16 && sizeof(Blob) == 24 && sizeof(ContainerInfo) == 48);

using ContainerCallback = bool(XBEM_GUEST_ABI*)(const ContainerInfo* info, void* context);
using BlobCallback = bool(XBEM_GUEST_ABI*)(const BlobInfo* info, void* context);

constexpr uint64_t kProviderMagic = 0x564f525053475842ull;   // "BXGSPROV"
constexpr uint64_t kContainerMagic = 0x544e4f4353475842ull;  // "BXGSCONT"
constexpr uint64_t kUpdateMagic = 0x4450555f53475842ull;     // "BXGS_UPD"

struct Provider {
  uint64_t magic = kProviderMagic;
  fs::path root;
};
struct Container {
  uint64_t magic = kContainerMagic;
  Provider* provider;
  std::string name;
  fs::path dir;
};
struct Update {
  uint64_t magic = kUpdateMagic;
  Container* container;
  std::string display_name;
  struct Op {
    std::string blob;
    bool remove;
    std::vector<uint8_t> data;
  };
  std::vector<Op> ops;
};

std::mutex g_lock;  // host save files (updates against reads and enumerations)

template <class T>
T* handle_from(uint64_t h, uint64_t magic) {
  auto* p = reinterpret_cast<T*>(h);
  if (!p) return nullptr;
  uint64_t m = 0;
  std::memcpy(&m, p, sizeof m);
  return m == magic ? p : nullptr;
}

std::string encode(std::string_view name) {
  static const char hex[] = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : name) {
    if (std::isalnum(c) || c == '-' || c == '_') {
      out += static_cast<char>(c);
    } else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 15];
    }
  }
  return out;
}

std::string decode(std::string_view name) {
  std::string out;
  for (size_t i = 0; i < name.size(); ++i) {
    if (name[i] == '%' && i + 2 < name.size()) {
      out += static_cast<char>(std::stoi(std::string(name.substr(i + 1, 2)), nullptr, 16));
      i += 2;
    } else {
      out += name[i];
    }
  }
  return out;
}

fs::path save_root() {
  if (const char* d = std::getenv("XBEM_SAVE_DIR"); d && *d) return d;
  if (const char* d = std::getenv("XDG_DATA_HOME"); d && *d) return fs::path(d) / "xbem" / "saves";
  const char* home = std::getenv("HOME");
  return fs::path(home ? home : ".") / ".local" / "share" / "xbem" / "saves";
}

bool valid_name(const char* name) {
  if (!name) return false;
  const size_t n = std::strlen(name);
  return n > 0 && n <= 256;
}

constexpr std::string_view kDisplayFile = ".display";

std::string read_text(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(f), {});
}

// Blob names and sizes of a container directory, sorted by name.
std::vector<std::pair<std::string, uint32_t>> list_blobs(const fs::path& dir) {
  std::vector<std::pair<std::string, uint32_t>> out;
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(dir, ec)) {
    const std::string file = e.path().filename().string();
    if (file.empty() || file[0] == '.' || !e.is_regular_file(ec)) continue;
    out.emplace_back(decode(file), static_cast<uint32_t>(e.file_size(ec)));
  }
  std::sort(out.begin(), out.end());
  return out;
}

struct ContainerEntry {
  std::string name, display_name;
  uint32_t blobs = 0;
  uint64_t size = 0;
  int64_t modified = 0;
};

ContainerEntry container_entry(const fs::path& dir) {
  ContainerEntry c;
  c.name = decode(dir.filename().string());
  c.display_name = read_text(dir / kDisplayFile);
  for (const auto& [name, size] : list_blobs(dir)) {
    ++c.blobs;
    c.size += size;
  }
  std::error_code ec;
  const auto t = fs::last_write_time(dir, ec);
  if (!ec)
    c.modified = std::chrono::duration_cast<std::chrono::seconds>(
                     std::chrono::clock_cast<std::chrono::system_clock>(t).time_since_epoch())
                     .count();
  return c;
}

// Calls `callback` for the containers whose name starts with `prefix`
// (sorted by name) until it returns false.
HRESULT enumerate_containers(Provider* p, const char* prefix, void* context, ContainerCallback callback) {
  if (!p || !callback) return E_INVALIDARG;
  std::vector<ContainerEntry> entries;
  {
    std::lock_guard guard(g_lock);
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(p->root, ec))
      if (e.is_directory(ec)) {
        ContainerEntry c = container_entry(e.path());
        if (!prefix || c.name.starts_with(prefix)) entries.push_back(std::move(c));
      }
  }
  std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
  for (const auto& c : entries) {
    const ContainerInfo info{c.name.c_str(), c.display_name.c_str(), c.blobs, c.size, c.modified, false};
    if (!callback(&info, context)) break;
  }
  return S_OK;
}

HRESULT XBEM_GUEST_ABI initialize_provider(ProbeObject* self, uint64_t user, const char* config, bool sync_on_demand,
                                           uint64_t* out) {
  if (!user || !out) return E_INVALIDARG;
  auto* p = new Provider;
  p->root = save_root() / encode(config ? config : "");
  std::error_code ec;
  fs::create_directories(p->root, ec);
  if (ec) {
    XBEM_WARN("xgamesave", "cannot create {}: {}", p->root.string(), ec.message());
    delete p;
    return E_GS_OUT_OF_LOCAL_STORAGE;
  }
  probe_log(self, 3,
            "XGameSaveInitializeProvider(" + std::string(config ? config : "") + ", sync on demand " +
                std::to_string(sync_on_demand) + ") -> " + p->root.string(),
            XBEM_RETURN_ADDRESS());
  XBEM_INFO("xgamesave", "provider for configuration {} in {}", config ? config : "", p->root.string());
  *out = reinterpret_cast<uint64_t>(p);
  return S_OK;
}

int g_identity_provider;  // XAsync identities (addresses only)
int g_identity_quota;
int g_identity_delete;
int g_identity_read;
int g_identity_submit;

HRESULT XBEM_GUEST_ABI initialize_provider_async(ProbeObject* self, uint64_t user, const char* config,
                                                 bool sync_on_demand, uint64_t async) {
  uint64_t handle = 0;
  const HRESULT hr = initialize_provider(self, user, config, sync_on_demand, &handle);
  return xasync_run_host(async, &g_identity_provider, hr, hr < 0 ? 0 : sizeof handle,
                         [handle](void* buffer) { std::memcpy(buffer, &handle, sizeof handle); });
}

HRESULT XBEM_GUEST_ABI initialize_provider_result(ProbeObject*, uint64_t async, uint64_t* out) {
  if (!out) return E_INVALIDARG;
  return xasync_result(async, &g_identity_provider, sizeof *out, out, nullptr);
}

void XBEM_GUEST_ABI close_provider(ProbeObject*, uint64_t provider) {
  delete handle_from<Provider>(provider, kProviderMagic);
}

HRESULT XBEM_GUEST_ABI remaining_quota(ProbeObject*, uint64_t provider, int64_t* out) {
  Provider* p = handle_from<Provider>(provider, kProviderMagic);
  if (!p || !out) return E_INVALIDARG;
  int64_t used = 0;
  std::lock_guard guard(g_lock);
  std::error_code ec;
  for (const auto& e : fs::recursive_directory_iterator(p->root, ec))
    if (e.is_regular_file(ec)) used += static_cast<int64_t>(e.file_size(ec));
  *out = std::max<int64_t>(0, kQuota - used);
  return S_OK;
}

HRESULT XBEM_GUEST_ABI remaining_quota_async(ProbeObject* self, uint64_t provider, uint64_t async) {
  int64_t quota = 0;
  const HRESULT hr = remaining_quota(self, provider, &quota);
  return xasync_run_host(async, &g_identity_quota, hr, hr < 0 ? 0 : sizeof quota,
                         [quota](void* buffer) { std::memcpy(buffer, &quota, sizeof quota); });
}

HRESULT XBEM_GUEST_ABI remaining_quota_result(ProbeObject*, uint64_t async, int64_t* out) {
  if (!out) return E_INVALIDARG;
  return xasync_result(async, &g_identity_quota, sizeof *out, out, nullptr);
}

HRESULT XBEM_GUEST_ABI delete_container(ProbeObject*, uint64_t provider, const char* name) {
  Provider* p = handle_from<Provider>(provider, kProviderMagic);
  if (!p) return E_INVALIDARG;
  if (!valid_name(name)) return E_GS_INVALID_CONTAINER_NAME;
  std::lock_guard guard(g_lock);
  std::error_code ec;
  fs::remove_all(p->root / encode(name), ec);
  XBEM_INFO("xgamesave", "deleted container {}", name);
  return S_OK;
}

HRESULT XBEM_GUEST_ABI delete_container_async(ProbeObject* self, uint64_t provider, const char* name,
                                              uint64_t async) {
  return xasync_run_host(async, &g_identity_delete, delete_container(self, provider, name), 0, nullptr);
}

HRESULT XBEM_GUEST_ABI status_result(ProbeObject*, uint64_t async) { return xasync_status(async, false); }

HRESULT XBEM_GUEST_ABI get_container_info(ProbeObject*, uint64_t provider, const char* name, void* context,
                                          ContainerCallback callback) {
  Provider* p = handle_from<Provider>(provider, kProviderMagic);
  if (!p || !callback) return E_INVALIDARG;
  if (!valid_name(name)) return E_GS_INVALID_CONTAINER_NAME;
  ContainerEntry c;
  {
    std::lock_guard guard(g_lock);
    const fs::path dir = p->root / encode(name);
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
      XBEM_DEBUG("xgamesave", "GetContainerInfo({}): no such container", name);
      return S_OK;  // the callback is not called
    }
    c = container_entry(dir);
  }
  const ContainerInfo info{c.name.c_str(), c.display_name.c_str(), c.blobs, c.size, c.modified, false};
  callback(&info, context);
  return S_OK;
}

HRESULT XBEM_GUEST_ABI enumerate_container_info(ProbeObject*, uint64_t provider, void* context,
                                                ContainerCallback callback) {
  return enumerate_containers(handle_from<Provider>(provider, kProviderMagic), nullptr, context, callback);
}

HRESULT XBEM_GUEST_ABI enumerate_container_info_by_name(ProbeObject*, uint64_t provider, const char* prefix,
                                                        void* context, ContainerCallback callback) {
  return enumerate_containers(handle_from<Provider>(provider, kProviderMagic), prefix, context, callback);
}

// Opening a container does not create its directory: that happens when an
// update is submitted, as on the console.
HRESULT XBEM_GUEST_ABI create_container(ProbeObject*, uint64_t provider, const char* name, uint64_t* out) {
  Provider* p = handle_from<Provider>(provider, kProviderMagic);
  if (!p || !out) return E_INVALIDARG;
  if (!valid_name(name)) return E_GS_INVALID_CONTAINER_NAME;
  auto* c = new Container;
  c->provider = p;
  c->name = name;
  c->dir = p->root / encode(name);
  XBEM_DEBUG("xgamesave", "container {} ({})", name, c->dir.string());
  *out = reinterpret_cast<uint64_t>(c);
  return S_OK;
}

void XBEM_GUEST_ABI close_container(ProbeObject*, uint64_t container) {
  delete handle_from<Container>(container, kContainerMagic);
}

HRESULT enumerate_blobs(Container* c, const char* prefix, void* context, BlobCallback callback) {
  if (!c || !callback) return E_INVALIDARG;
  std::vector<std::pair<std::string, uint32_t>> blobs;
  {
    std::lock_guard guard(g_lock);
    blobs = list_blobs(c->dir);
  }
  for (const auto& [name, size] : blobs) {
    if (prefix && !name.starts_with(prefix)) continue;
    const BlobInfo info{name.c_str(), size};
    if (!callback(&info, context)) break;
  }
  return S_OK;
}

HRESULT XBEM_GUEST_ABI enumerate_blob_info(ProbeObject*, uint64_t container, void* context, BlobCallback callback) {
  return enumerate_blobs(handle_from<Container>(container, kContainerMagic), nullptr, context, callback);
}

HRESULT XBEM_GUEST_ABI enumerate_blob_info_by_name(ProbeObject*, uint64_t container, const char* prefix,
                                                   void* context, BlobCallback callback) {
  return enumerate_blobs(handle_from<Container>(container, kContainerMagic), prefix, context, callback);
}

// The blobs a read returns: the named ones (all of the container's when no
// names are given), with their contents.
struct ReadSet {
  HRESULT status = S_OK;
  std::vector<std::pair<std::string, std::vector<uint8_t>>> blobs;

  // Bytes of the result: the Blob array, then each name and its data.
  size_t size() const {
    size_t n = blobs.size() * sizeof(Blob);
    for (const auto& [name, data] : blobs) n += name.size() + 1 + data.size();
    return n;
  }
  void write(void* buffer) const {
    auto* out = static_cast<Blob*>(buffer);
    auto* bytes = reinterpret_cast<uint8_t*>(out + blobs.size());
    for (size_t i = 0; i < blobs.size(); ++i) {
      const auto& [name, data] = blobs[i];
      std::memcpy(bytes, name.c_str(), name.size() + 1);
      out[i].info.name = reinterpret_cast<const char*>(bytes);
      bytes += name.size() + 1;
      if (!data.empty()) std::memcpy(bytes, data.data(), data.size());
      out[i].info.size = static_cast<uint32_t>(data.size());
      out[i].data = bytes;
      bytes += data.size();
    }
  }
};

ReadSet read_blobs(Container* c, const char* const* names, uint32_t count) {
  ReadSet r;
  if (!c || (count && !names)) {
    r.status = E_INVALIDARG;
    return r;
  }
  std::lock_guard guard(g_lock);
  std::vector<std::string> wanted;
  if (count) {
    for (uint32_t i = 0; i < count; ++i) wanted.emplace_back(names[i] ? names[i] : "");
  } else {
    for (const auto& [name, size] : list_blobs(c->dir)) wanted.push_back(name);
  }
  for (const auto& name : wanted) {
    std::ifstream f(c->dir / encode(name), std::ios::binary);
    if (!f) {
      XBEM_DEBUG("xgamesave", "ReadBlobData({}/{}): not found", c->name, name);
      r.status = E_GS_BLOB_NOT_FOUND;
      r.blobs.clear();
      return r;
    }
    r.blobs.emplace_back(name, std::vector<uint8_t>(std::istreambuf_iterator<char>(f), {}));
  }
  XBEM_DEBUG("xgamesave", "ReadBlobData({}): {} blobs", c->name, r.blobs.size());
  return r;
}

HRESULT XBEM_GUEST_ABI read_blob_data(ProbeObject*, uint64_t container, const char* const* names, uint32_t* count,
                                      size_t size, Blob* out) {
  if (!count) return E_INVALIDARG;
  const ReadSet r = read_blobs(handle_from<Container>(container, kContainerMagic), names, *count);
  if (r.status < 0) return r.status;
  if (!out || size < r.size()) return E_GS_PROVIDED_BUFFER_TOO_SMALL;
  r.write(out);
  *count = static_cast<uint32_t>(r.blobs.size());
  return S_OK;
}

HRESULT XBEM_GUEST_ABI read_blob_data_async(ProbeObject*, uint64_t container, const char* const* names,
                                            uint32_t count, uint64_t async) {
  auto r = std::make_shared<ReadSet>(read_blobs(handle_from<Container>(container, kContainerMagic), names, count));
  return xasync_run_host(async, &g_identity_read, r->status, r->status < 0 ? 0 : r->size(),
                         [r](void* buffer) { r->write(buffer); });
}

HRESULT XBEM_GUEST_ABI read_blob_data_result(ProbeObject*, uint64_t async, size_t size, Blob* out, uint32_t* count) {
  if (!count) return E_INVALIDARG;
  size_t used = 0;
  HRESULT hr = xasync_result(async, &g_identity_read, size, out, &used);
  if (hr == static_cast<HRESULT>(0x8007007A)) return E_GS_PROVIDED_BUFFER_TOO_SMALL;
  if (hr < 0) return hr;
  // The blob array comes first and the first name right after it.
  uint32_t n = 0;
  if (used)
    n = static_cast<uint32_t>((reinterpret_cast<const uint8_t*>(out[0].info.name) - reinterpret_cast<uint8_t*>(out)) /
                              sizeof(Blob));
  *count = n;
  return S_OK;
}

HRESULT XBEM_GUEST_ABI create_update(ProbeObject*, uint64_t container, const char* display_name, uint64_t* out) {
  Container* c = handle_from<Container>(container, kContainerMagic);
  if (!c || !out) return E_INVALIDARG;
  auto* u = new Update;
  u->container = c;
  u->display_name = display_name ? display_name : "";
  *out = reinterpret_cast<uint64_t>(u);
  return S_OK;
}

void XBEM_GUEST_ABI close_update(ProbeObject*, uint64_t update) { delete handle_from<Update>(update, kUpdateMagic); }

HRESULT XBEM_GUEST_ABI submit_blob_write(ProbeObject*, uint64_t update, const char* name, const uint8_t* data,
                                         size_t size) {
  Update* u = handle_from<Update>(update, kUpdateMagic);
  if (!u || !valid_name(name) || (size && !data) || size > 16u << 20) return E_INVALIDARG;
  u->ops.push_back({name, false, std::vector<uint8_t>(data, data + size)});
  return S_OK;
}

HRESULT XBEM_GUEST_ABI submit_blob_delete(ProbeObject*, uint64_t update, const char* name) {
  Update* u = handle_from<Update>(update, kUpdateMagic);
  if (!u || !valid_name(name)) return E_INVALIDARG;
  u->ops.push_back({name, true, {}});
  return S_OK;
}

HRESULT XBEM_GUEST_ABI submit_update(ProbeObject*, uint64_t update) {
  Update* u = handle_from<Update>(update, kUpdateMagic);
  if (!u) return E_INVALIDARG;
  const Container* c = u->container;
  std::lock_guard guard(g_lock);
  std::error_code ec;
  fs::create_directories(c->dir, ec);
  if (ec) return E_GS_OUT_OF_LOCAL_STORAGE;
  size_t bytes = 0;
  for (const auto& op : u->ops) {
    const fs::path file = c->dir / encode(op.blob);
    if (op.remove) {
      fs::remove(file, ec);
      continue;
    }
    const fs::path tmp = c->dir / (".tmp-" + encode(op.blob));
    {
      std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
      f.write(reinterpret_cast<const char*>(op.data.data()), static_cast<std::streamsize>(op.data.size()));
      if (!f) return E_GS_OUT_OF_LOCAL_STORAGE;
    }
    fs::rename(tmp, file, ec);
    if (ec) return E_GS_OUT_OF_LOCAL_STORAGE;
    bytes += op.data.size();
  }
  if (!u->display_name.empty()) std::ofstream(c->dir / kDisplayFile, std::ios::trunc) << u->display_name;
  fs::last_write_time(c->dir, fs::file_time_type::clock::now(), ec);
  XBEM_INFO("xgamesave", "saved container {} ({} changes, {} bytes)", c->name, u->ops.size(), bytes);
  return S_OK;
}

HRESULT XBEM_GUEST_ABI submit_update_async(ProbeObject* self, uint64_t update, uint64_t async) {
  return xasync_run_host(async, &g_identity_submit, submit_update(self, update), 0, nullptr);
}

template <class F>
void* fn(F f) {
  return reinterpret_cast<void*>(f);
}

constexpr uint8_t kXGameSaveIid[16] = {0xaf, 0xf3, 0xff, 0x1b, 0x4a, 0xf1, 0xa3, 0x40,
                                       0x8e, 0x35, 0x9a, 0xda, 0x90, 0x65, 0x93, 0xf9};

}  // namespace

void* xgamesave_api(const uint8_t iid[16]) {
  if (std::memcmp(iid, kXGameSaveIid, 16) != 0) return nullptr;
  static const ProbeVtable vtable = gdk_vtable({
      {3, fn(&initialize_provider)},
      {4, fn(&initialize_provider_async)},
      {5, fn(&initialize_provider_result)},
      {6, fn(&close_provider)},
      {7, fn(&remaining_quota)},
      {8, fn(&remaining_quota_async)},
      {9, fn(&remaining_quota_result)},
      {10, fn(&delete_container)},
      {11, fn(&delete_container_async)},
      {12, fn(&status_result)},
      {13, fn(&get_container_info)},
      {14, fn(&enumerate_container_info)},
      {15, fn(&enumerate_container_info_by_name)},
      {16, fn(&create_container)},
      {17, fn(&close_container)},
      {18, fn(&enumerate_blob_info)},
      {19, fn(&enumerate_blob_info_by_name)},
      {20, fn(&read_blob_data)},
      {21, fn(&read_blob_data_async)},
      {22, fn(&read_blob_data_result)},
      {23, fn(&create_update)},
      {24, fn(&close_update)},
      {25, fn(&submit_blob_write)},
      {26, fn(&submit_blob_delete)},
      {27, fn(&submit_update)},
      {28, fn(&submit_update_async)},
      {29, fn(&status_result)},
  });
  static void* object = make_probe_object("xgameruntime.XGameSave", &vtable);
  return object;
}

}  // namespace xbem::hle
