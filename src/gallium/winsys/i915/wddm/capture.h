// SPDX-License-Identifier: MIT
// Capture runs the actual Gallium pipeline but never submits or fabricates pixels.
static unsigned live, captures;
static void *memory[16];
static unsigned alloc_mem(void *d, unsigned size, unsigned stride)
{
   for (unsigned i = 1; i < 16; i++)
      if (!memory[i] && (memory[i] = calloc(1, size))) { live++; return i; }
   return 0;
}
static void free_mem(void *d, unsigned h) { free(memory[h]); memory[h] = NULL; live--; }
static void *lock_mem(void *d, unsigned h, int mode) { return memory[h]; }
static int unlock_mem(void *d, unsigned h) { return 1; }
static void close_mem(void *d) {}
static int idle_mem(void *d, unsigned h) { return 1; }
static int wait_mem(void *d) { return 1; }
static int capture(void *d, const uint32_t *words, unsigned n, const struct i915_reloc *relocs,
                   unsigned nr, const unsigned *handles, const uint8_t *written, unsigned nh)
{
   printf("capture words=%u relocs=%u buffers=%u\n", n, nr, nh);
   for (unsigned i = 0; i < nr; i++)
      printf("reloc word=%u bo=%u offset=%u write=%u\n", relocs[i].word, handles[relocs[i].buffer],
             relocs[i].offset, relocs[i].write);
   for (unsigned i = 0; i < n; i++)
      printf("%08x%c", words[i], (i % 8 == 7 || i+1 == n) ? '\n' : ' ');
   captures++;
   return 1;
}
