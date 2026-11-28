/* F1: a generated function must preserve rbx/r12-r15 across its body.
 * We load sentinels into the four callee-saved GPRs with inline asm, call the
 * compiler-generated function, then read them back. The compiler's own
 * printf/runtime calls are ABI-clean, so any sentinel loss is the generated
 * prologue/epilogue (or a home slot aliasing the push area).
 *
 * Built with: gcc -no-pie -O1 -o harness callee_saved.c generated.s runtime...
 */
#include <stdint.h>
#include <stdio.h>

extern int64_t sml_abi_probe(int64_t x);

#define SENTINEL_RBX 0x1111111111111111LL
#define SENTINEL_R12 0x2222222222222222LL
#define SENTINEL_R13 0x3333333333333333LL
#define SENTINEL_R14 0x4444444444444444LL
#define SENTINEL_R15 0x5555555555555555LL

int main(void) {
  int64_t rbx = 0, r12 = 0, r13 = 0, r14 = 0, r15 = 0, result = 0;

  __asm__ volatile(
      "push %%rbx\n\t"
      "push %%r12\n\t"
      "push %%r13\n\t"
      "push %%r14\n\t"
      "push %%r15\n\t"
      "mov %5, %%rbx\n\t"
      "mov %6, %%r12\n\t"
      "mov %7, %%r13\n\t"
      "mov %8, %%r14\n\t"
      "mov %9, %%r15\n\t"
      "mov %10, %%rdi\n\t"
      "call sml_abi_probe\n\t"
      "mov %%rbx, %0\n\t"
      "mov %%r12, %1\n\t"
      "mov %%r13, %2\n\t"
      "mov %%r14, %3\n\t"
      "mov %%r15, %4\n\t"
      "pop %%r15\n\t"
      "pop %%r14\n\t"
      "pop %%r13\n\t"
      "pop %%r12\n\t"
      "pop %%rbx\n\t"
      : "=r"(rbx), "=r"(r12), "=r"(r13), "=r"(r14), "=r"(r15), "=r"(result)
      : "r"(SENTINEL_RBX), "r"(SENTINEL_R12), "r"(SENTINEL_R13),
        "r"(SENTINEL_R14), "r"(SENTINEL_R15), "r"((int64_t)41)
      : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11",
        "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
        "memory", "cc");

  if (result != 42) {
    printf("FAIL result=%lld (expected 42)\n", (long long)result);
    return 1;
  }
  if (rbx != SENTINEL_RBX || r12 != SENTINEL_R12 || r13 != SENTINEL_R13 ||
      r14 != SENTINEL_R14 || r15 != SENTINEL_R15) {
    printf("FAIL callee-saved clobbered: rbx=%llx r12=%llx r13=%llx r14=%llx r15=%llx\n",
           (unsigned long long)rbx, (unsigned long long)r12,
           (unsigned long long)r13, (unsigned long long)r14,
           (unsigned long long)r15);
    return 1;
  }
  printf("OK\n");
  return 0;
}
