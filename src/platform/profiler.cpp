#include "platform/profiler.h"

#include <dirent.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "common/log.h"

namespace xbem::platform {
namespace {

constexpr size_t kSamples = 1 << 20;
struct Sample {
  uint64_t rip;
  int32_t tid;
};
Sample g_samples[kSamples];
std::atomic<uint64_t> g_next{0};

void on_prof(int, siginfo_t*, void* uc) {
  const uint64_t i = g_next.fetch_add(1, std::memory_order_relaxed);
  if (i >= kSamples) return;
  const auto* ctx = static_cast<const ucontext_t*>(uc);
  g_samples[i].rip = static_cast<uint64_t>(ctx->uc_mcontext.gregs[REG_RIP]);
  g_samples[i].tid = static_cast<int32_t>(syscall(SYS_gettid));
}

// Wall-clock samples of chosen threads (XBEM_PROFILE_WALL=name,name: names
// as in /proc/self/task/*/comm, e.g. guest-344): where they are, running or
// blocked, as host call stacks (guest frames end the unwinding).
constexpr int kWallDepth = 12;
constexpr size_t kWallSamples = 1 << 16;
struct WallSample {
  int32_t tid;
  int32_t depth;
  void* frames[kWallDepth];
};
WallSample g_wall[kWallSamples];
std::atomic<uint64_t> g_wall_next{0};

void on_wall(int, siginfo_t*, void*) {
  const int saved = errno;
  const uint64_t i = g_wall_next.fetch_add(1, std::memory_order_relaxed);
  if (i < kWallSamples) {
    g_wall[i].tid = static_cast<int32_t>(syscall(SYS_gettid));
    g_wall[i].depth = backtrace(g_wall[i].frames, kWallDepth);
  }
  errno = saved;
}

std::string thread_name(int tid) {
  std::ifstream in(std::format("/proc/self/task/{}/comm", tid));
  std::string s;
  std::getline(in, s);
  return s;
}

// Host code: "lib+0xoff" (the file offset base that addr2line takes), or
// "lib!symbol+0xoff" when the dynamic symbol table names it.
std::string describe_host(uint64_t rip) {
  Dl_info info{};
  if (!dladdr(reinterpret_cast<void*>(rip), &info) || !info.dli_fname) return {};
  const char* base = std::strrchr(info.dli_fname, '/');
  base = base ? base + 1 : info.dli_fname;
  if (info.dli_sname && info.dli_saddr)
    return std::format("{}!{}+{:#x}", base, info.dli_sname, rip - reinterpret_cast<uint64_t>(info.dli_saddr));
  return std::format("{}+{:#x}", base, rip - reinterpret_cast<uint64_t>(info.dli_fbase));
}

void report(AddressDescriber describer, double seconds) {
  const uint64_t n = std::min<uint64_t>(g_next.exchange(0), kSamples);
  if (!n) return;
  std::vector<Sample> s(g_samples, g_samples + n);
  // Places: by function-sized buckets would need symbols; 64-byte buckets of
  // the instruction address keep nearby samples together.
  std::unordered_map<uint64_t, uint32_t> by_place;
  std::unordered_map<int, uint32_t> by_thread;
  for (const Sample& x : s) ++by_place[x.rip & ~uint64_t{63}], ++by_thread[x.tid];
  std::vector<std::pair<uint32_t, uint64_t>> places;
  for (auto [p, c] : by_place) places.emplace_back(c, p);
  std::sort(places.rbegin(), places.rend());
  std::vector<std::pair<uint32_t, int>> threads;
  for (auto [t, c] : by_thread) threads.emplace_back(c, t);
  std::sort(threads.rbegin(), threads.rend());
  // By module (what describes the place up to its '+').
  std::map<std::string, uint32_t> by_module;
  std::vector<std::string> names;
  for (size_t i = 0; i < places.size(); ++i) {
    std::string d = describe_host(places[i].second);
    if (d.empty() && describer) {
      char buf[256] = {};
      describer(places[i].second, buf, sizeof buf);
      d = buf;
    }
    if (d.empty()) d = std::format("{:#x}", places[i].second);
    const size_t cut = d.find_first_of("+!");
    by_module[d.substr(0, cut)] += places[i].first;
    if (i < 40) names.push_back(std::move(d));
  }
  std::string text = std::format("{} samples over {:.0f} s ({:.2f} cores busy)\n  threads:", n, seconds,
                                 static_cast<double>(n) / 1000.0 / seconds);
  for (size_t i = 0; i < threads.size() && i < 12; ++i)
    text += std::format(" {}({})={:.1f}%", thread_name(threads[i].second), threads[i].second,
                        100.0 * threads[i].first / n);
  std::vector<std::pair<uint32_t, std::string>> mods;
  for (auto& [m, c] : by_module) mods.emplace_back(c, m);
  std::sort(mods.rbegin(), mods.rend());
  text += "\n  modules:";
  for (size_t i = 0; i < mods.size() && i < 10; ++i)
    text += std::format(" {}={:.1f}%", mods[i].second, 100.0 * mods[i].first / n);
  text += "\n  places:";
  for (size_t i = 0; i < names.size(); ++i) text += std::format("\n    {:5.1f}% {}", 100.0 * places[i].first / n, names[i]);
  XBEM_INFO("profile", "{}", text);
}

std::string describe_frame(void* f) {
  const uint64_t a = reinterpret_cast<uint64_t>(f);
  Dl_info info{};
  if (!dladdr(f, &info) || !info.dli_fname) return std::format("{:#x}", a);
  const char* base = std::strrchr(info.dli_fname, '/');
  base = base ? base + 1 : info.dli_fname;
  if (info.dli_sname && info.dli_saddr)
    return std::format("{}!{}", base, info.dli_sname);
  return std::format("{}+{:#x}", base, a - reinterpret_cast<uint64_t>(info.dli_fbase));
}

void report_wall(double seconds) {
  const uint64_t n = std::min<uint64_t>(g_wall_next.exchange(0), kWallSamples);
  if (!n) return;
  // Per thread, the commonest stacks (frames 0-1 are this handler and the
  // signal return).
  std::map<int, std::map<std::vector<void*>, uint32_t>> stacks;
  std::map<int, uint32_t> totals;
  for (uint64_t i = 0; i < n; ++i) {
    const WallSample& w = g_wall[i];
    std::vector<void*> key;
    for (int k = 2; k < w.depth; ++k) key.push_back(w.frames[k]);
    ++stacks[w.tid][key];
    ++totals[w.tid];
  }
  std::string text = std::format("wall-clock samples over {:.0f} s", seconds);
  for (auto& [tid, by_stack] : stacks) {
    std::vector<std::pair<uint32_t, const std::vector<void*>*>> v;
    for (auto& [k, c] : by_stack) v.emplace_back(c, &k);
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
    text += std::format("\n  {}({}): {} samples", thread_name(tid), tid, totals[tid]);
    // Where the thread was, by the module of the interrupted code and the
    // first frame of this program below it (guest code has no module).
    std::map<std::string, uint32_t> by_where;
    for (auto& [k, c] : by_stack) {
      std::string leaf = k.empty() ? "?" : describe_frame(k[0]);
      leaf = leaf.substr(0, leaf.find_first_of("+!"));
      if (leaf.starts_with("0x")) leaf = "guest";
      std::string own;
      int owned = 0;
      for (void* f : k) {
        const std::string d = describe_frame(f);
        if (!d.starts_with("xbem+")) continue;
        own += (owned ? " < " : "") + d;
        if (++owned == 2) break;
      }
      by_where[leaf + (own.empty() ? "" : " < " + own)] += c;
    }
    std::vector<std::pair<uint32_t, std::string>> where;
    for (auto& [w, c] : by_where) where.emplace_back(c, w);
    std::sort(where.rbegin(), where.rend());
    text += "\n    by place:";
    for (size_t i = 0; i < where.size() && i < 24; ++i)
      text += std::format(" [{:.1f}% {}]", 100.0 * where[i].first / totals[tid], where[i].second);
    for (size_t i = 0; i < v.size() && i < 8; ++i) {
      text += std::format("\n    {:5.1f}%", 100.0 * v[i].first / totals[tid]);
      for (void* f : *v[i].second) text += " < " + describe_frame(f);
    }
  }
  XBEM_INFO("profile", "{}", text);
}

std::vector<int> wall_tids(const std::vector<std::string>& names) {
  std::vector<int> out;
  if (DIR* d = opendir("/proc/self/task")) {
    while (dirent* e = readdir(d)) {
      if (e->d_name[0] == '.') continue;
      const int tid = std::atoi(e->d_name);
      const std::string name = thread_name(tid);
      for (const std::string& want : names)
        if (name == want || want == "all") out.push_back(tid);
    }
    closedir(d);
  }
  return out;
}

}  // namespace

void start_profiler(AddressDescriber describer) {
  const char* v = std::getenv("XBEM_PROFILE");
  if (!v || !*v) return;
  const double seconds = std::max(1.0, std::atof(v));
  struct sigaction sa{};
  sa.sa_sigaction = on_prof;
  sa.sa_flags = SA_SIGINFO | SA_RESTART;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGPROF, &sa, nullptr);
  itimerval it{};
  it.it_interval.tv_usec = 1000;  // one sample per ms of process CPU time
  it.it_value.tv_usec = 1000;
  setitimer(ITIMER_PROF, &it, nullptr);
  std::thread([describer, seconds] {
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGPROF);
    pthread_sigmask(SIG_BLOCK, &block, nullptr);
    for (;;) {
      std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
      report(describer, seconds);
    }
  }).detach();
  XBEM_INFO("profile", "CPU profile every {:.0f} s (XBEM_PROFILE)", seconds);
  if (const char* w = std::getenv("XBEM_PROFILE_WALL"); w && *w) {
    std::vector<std::string> names;
    for (std::string_view rest = w; !rest.empty();) {
      const size_t c = rest.find(',');
      names.emplace_back(rest.substr(0, c));
      rest = c == std::string_view::npos ? std::string_view{} : rest.substr(c + 1);
    }
    void* warm[2];
    backtrace(warm, 2);  // loads the unwinder outside a signal handler
    struct sigaction wa{};
    wa.sa_sigaction = on_wall;
    wa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&wa.sa_mask);
    sigaction(SIGRTMIN + 6, &wa, nullptr);
    std::thread([names, seconds] {
      sigset_t block;
      sigemptyset(&block);
      sigaddset(&block, SIGPROF);
      pthread_sigmask(SIG_BLOCK, &block, nullptr);
      auto next_report = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
      std::vector<int> tids;
      for (int tick = 0;; ++tick) {
        if (tick % 250 == 0) tids = wall_tids(names);
        for (int tid : tids) syscall(SYS_tgkill, getpid(), tid, SIGRTMIN + 6);
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
        if (std::chrono::steady_clock::now() >= next_report) {
          report_wall(seconds);
          next_report += std::chrono::duration<double>(seconds);
        }
      }
    }).detach();
  }
}

}  // namespace xbem::platform
