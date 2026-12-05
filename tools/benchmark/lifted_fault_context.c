// Build as a freestanding Windows PE with no CRT. The launcher supplies
// the runtime, but the kernels and timing calls below are lifted.
#include <stdint.h>
#include <windows.h>

#define NOINLINE __attribute__((noinline, noipa))
#define COUNT (1u << 16)
#define ROUNDS 96u

static uint32_t data[COUNT];
static volatile uint32_t result;

NOINLINE uint32_t contiguous(void) {
  for (unsigned r = 0; r < ROUNDS + 1; ++r)
    for (unsigned i = 0; i < COUNT; ++i)
      data[i] += 17;
  return data[COUNT / 2];
}

static NOINLINE void make_chain(void) {
  for (unsigned i = 0; i < COUNT; ++i)
    data[i] = (i + 257) & (COUNT - 1);
}

NOINLINE uint32_t chase(void) {
  uint32_t i = 1;
  for (unsigned n = 0; n < COUNT * ROUNDS + 9; ++n)
    i = data[i];
  return i;
}

NOINLINE uint32_t arithmetic(void) {
  uint32_t x = 17;
  for (unsigned i = 0; i < (1u << 23); ++i) {
    x += i;
    x ^= x >> 13;
    x *= 0x5bd1e995u;
    x ^= x << 7;
  }
  return x;
}

typedef float Vec4 __attribute__((vector_size(16)));
static const Vec4 scale = {0.5f, 0.25f, 0.125f, 0.5f};
static const Vec4 add = {0.5f, 0.75f, 0.875f, 0.5f};

NOINLINE uint32_t sse(void) {
  Vec4 v = {0, 0, 0, 0};
  for (unsigned i = 0; i < (1u << 19); ++i)
    __asm__ volatile("mulps %1, %0; addps %2, %0" : "+x"(v) : "m"(scale), "m"(add));
  uint32_t bits;
  __asm__("movd %1, %0" : "=r"(bits) : "x"(v));
  return bits;
}

static const double increment = 0.125;

NOINLINE uint32_t x87(void) {
  double v = 0;
  for (unsigned i = 0; i < (1u << 18); ++i)
    __asm__ volatile("fldl %0; faddl %1; fstpl %0" : "+m"(v) : "m"(increment) : "st");
  return (uint32_t)v;
}

NOINLINE uint32_t step(uint32_t x) {
  return x * 1664525u + 1013904223u;
}

NOINLINE uint32_t calls(void) {
  uint32_t x = 1;
  for (unsigned i = 0; i < (1u << 20); ++i)
    x = step(x);
  return x;
}

static void print_sample(const char* name, uint64_t ticks, uint64_t frequency, uint32_t value) {
  static const char hex[] = "0123456789abcdef";
  char line[64], *end = line;
  while (*name) *end++ = *name++;
  const uint64_t fields[] = {ticks, frequency, value};
  for (unsigned i = 0; i < 3; ++i) {
    *end++ = ' ';
    for (int shift = 60; shift >= 0; shift -= 4)
      *end++ = hex[(fields[i] >> shift) & 15];
  }
  *end++ = '\n';
  DWORD written;
  WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line, (DWORD)(end - line), &written, 0);
}

#define MEASURE(kernel) do { \
  QueryPerformanceCounter(&start); \
  result = kernel(); \
  QueryPerformanceCounter(&end); \
  print_sample(#kernel, end.QuadPart - start.QuadPart, frequency.QuadPart, result); \
} while (0)

__declspec(noreturn) void entry(void) {
  LARGE_INTEGER start, end, frequency;
  if (!QueryPerformanceFrequency(&frequency)) ExitProcess(1);
  MEASURE(contiguous);
  make_chain();
  MEASURE(chase);
  MEASURE(arithmetic);
  MEASURE(sse);
  MEASURE(x87);
  MEASURE(calls);
  ExitProcess(42);
}
