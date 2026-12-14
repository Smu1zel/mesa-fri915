// SPDX-License-Identifier: MIT
// Capture runs the actual Gallium pipeline but never submits or fabricates pixels.
static unsigned live, captures;
static void *memory[16];
static unsigned alloc_mem(void *d, unsigned size)
{
   for (unsigned i = 1; i < 16; i++)
      if (!memory[i] && (memory[i] = calloc(1, size))) { live++; return i; }
   return 0;
}
static void free_mem(void *d, unsigned h) { free(memory[h]); memory[h] = NULL; live--; }
static void *lock_mem(void *d, unsigned h, int write) { return memory[h]; }
static int unlock_mem(void *d, unsigned h) { return 1; }
static void close_mem(void *d) {}
static int capture(void *d, unsigned h, const uint32_t *words, unsigned n,
                   unsigned index, unsigned usage)
{
   printf("capture bo=%u words=%u reloc=%u usage=%u\n", h, n, index, usage);
   for (unsigned i = 0; i < n; i++)
      printf("%08x%c", words[i], (i % 8 == 7 || i+1 == n) ? '\n' : ' ');
   captures++;
   return 1;
}
