/* Registers survive emulated instructions (host SIGILL handler) under load:
   several threads run EXTRQ, MONITORX/MWAITX and CLZERO with every other
   general-purpose register holding a known value, then check them. */
#include "guest.h"

#define NUM_THREADS 8
#define ITERATIONS 20000

static volatile int g_bad;
static volatile uint64_t g_bad_value;
static __attribute__((aligned(64))) uint8_t g_lines[NUM_THREADS][128];

static DWORD worker(void* arg) {
  const uint64_t seed = 0x1111111111111111ull * (uint64_t)((intptr_t)arg + 1);
  void* line = g_lines[(intptr_t)arg];
  for (int i = 0; i < ITERATIONS; ++i) {
    uint64_t out[12];
    /* ctx[0] = seed, ctx[1] = cache line, ctx[2] = out; kept on the stack. */
    uint64_t ctx[3] = {seed, (uint64_t)line, (uint64_t)out};
    uint64_t* p = ctx;
    __asm__ volatile(
        "push %%rbx\n push %%rbp\n push %%r12\n push %%r13\n push %%r14\n push %%r15\n push %%rdi\n push %%rsi\n"
        "push %%rax\n"
        "mov 0(%%rax), %%rbx\n lea 1(%%rbx), %%rbp\n lea 2(%%rbx), %%r12\n lea 3(%%rbx), %%r13\n"
        "lea 4(%%rbx), %%r14\n lea 5(%%rbx), %%r15\n lea 6(%%rbx), %%rdi\n lea 7(%%rbx), %%rsi\n"
        "lea 8(%%rbx), %%r8\n lea 9(%%rbx), %%r9\n lea 10(%%rbx), %%r10\n lea 11(%%rbx), %%r11\n"
        ".byte 0x66, 0x0f, 0x78, 0xc0, 0x08, 0x00\n"   /* extrq xmm0, 8, 0 */
        "mov (%%rsp), %%rax\n mov 8(%%rax), %%rax\n xor %%ecx, %%ecx\n xor %%edx, %%edx\n"
        ".byte 0x0f, 0x01, 0xfa\n"                     /* monitorx */
        "xor %%eax, %%eax\n xor %%ecx, %%ecx\n"
        ".byte 0x0f, 0x01, 0xfb\n"                     /* mwaitx */
        "mov (%%rsp), %%rax\n mov 8(%%rax), %%rax\n"
        ".byte 0x0f, 0x01, 0xfc\n"                     /* clzero */
        "pop %%rax\n mov 16(%%rax), %%rax\n"
        "mov %%rbx, 0(%%rax)\n mov %%rbp, 8(%%rax)\n mov %%r12, 16(%%rax)\n mov %%r13, 24(%%rax)\n"
        "mov %%r14, 32(%%rax)\n mov %%r15, 40(%%rax)\n mov %%rdi, 48(%%rax)\n mov %%rsi, 56(%%rax)\n"
        "mov %%r8, 64(%%rax)\n mov %%r9, 72(%%rax)\n mov %%r10, 80(%%rax)\n mov %%r11, 88(%%rax)\n"
        "pop %%rsi\n pop %%rdi\n pop %%r15\n pop %%r14\n pop %%r13\n pop %%r12\n pop %%rbp\n pop %%rbx\n"
        : "+a"(p)
        :
        : "rcx", "rdx", "r8", "r9", "r10", "r11", "xmm0", "memory", "cc");
    for (int k = 0; k < 12; ++k)
      if (out[k] != seed + (uint64_t)k) {
        g_bad_value = out[k];
        g_bad = k + 1;
      }
  }
  return 0;
}

/* A CLZERO clearing loop in GTA VI's form: rewritten at load time. */
static __attribute__((aligned(64))) uint8_t g_clear[320];

static void clear_loop(void* from, void* to) {
  __asm__ volatile(
      "mov %0, %%rax\n"
      "1: .byte 0x0f, 0x01, 0xfc\n"  /* clzero */
      "add $0x40, %%rax\n"
      "cmp %1, %%rax\n"
      "jb 1b\n"
      :
      : "r"(from), "r"(to)
      : "rax", "memory", "cc");
}

DWORD guest_main(void* peb) {
  (void)peb;
  for (int i = 0; i < 320; ++i) g_clear[i] = 0xAB;
  clear_loop(g_clear + 64, g_clear + 256);
  CHECK(g_clear[63] == 0xAB && g_clear[64] == 0 && g_clear[255] == 0 && g_clear[256] == 0xAB);
  HANDLE threads[NUM_THREADS];
  for (int i = 0; i < NUM_THREADS; ++i) threads[i] = CreateThread(0, 0, worker, (void*)(intptr_t)i, 0, 0);
  for (int i = 0; i < NUM_THREADS; ++i) WaitForSingleObject(threads[i], 0xFFFFFFFF);
  if (g_bad) {
    say_num("bad register", g_bad - 1);
    say_num("bad value", (int64_t)g_bad_value);
  }
  CHECK(!g_bad);
  return (DWORD)finish("sigregs");
}
