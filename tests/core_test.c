/* Core regression test.
 *
 * Loads the built core through the libretro API, runs a synthetic ROM
 * (deterministic pseudo-random code and data, so the CPU executes loads,
 * stores and branches all over memory) in fast and accurate CPU mode, and
 * hashes every video frame and periodic save states. The hashes must match
 * core_test.txt exactly. Also checks retro_serialize: an exact-size buffer
 * succeeds, one byte short fails, and restoring a state replays the same
 * frames and sound.
 *
 *   core_test <core .so/.dll> <golden file>    check
 *   core_test <core .so/.dll> --print          print hashes */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>

#ifdef _WIN32
#include <windows.h>
#define LOAD_LIB(p) ((void *)LoadLibraryA(p))
#define LOAD_SYM(h, s) ((void *)GetProcAddress((HMODULE)(h), s))
#else
#include <dlfcn.h>
#define LOAD_LIB(p) dlopen(p, RTLD_NOW | RTLD_LOCAL)
#define LOAD_SYM(h, s) dlsym(h, s)
#endif

#include "libretro.h"

#define ROM_SIZE (1 << 17)
#define FRAMES   60

static const char *cpu_mode;
static uint32_t video_hash;
static uint32_t audio_hash;

static uint32_t fnv(uint32_t h, const void *p, size_t n)
{
   const uint8_t *b = (const uint8_t *)p;
   size_t i;
   for(i = 0; i < n; i++)
      h = (h ^ b[i]) * 16777619u;
   return h;
}

static void log_printf(enum retro_log_level level, const char *fmt, ...)
{
   (void)level; (void)fmt;
}

static bool environ_cb(unsigned cmd, void *data)
{
   switch(cmd)
   {
      case RETRO_ENVIRONMENT_GET_VARIABLE:
      {
         struct retro_variable *var = (struct retro_variable *)data;
         if(var->key && !strcmp(var->key, "vb_cpu_emulation"))
         {
            var->value = cpu_mode;
            return true;
         }
         return false;
      }
      case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
         ((struct retro_log_callback *)data)->log = log_printf;
         return true;
      case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
      case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
      case RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL:
      case RETRO_ENVIRONMENT_SET_GEOMETRY:
      case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO:
         return true;
      default:
         return false;
   }
}

/* Hashes XRGB8888 pixel values low byte first, so hashes match on any
 * endianness. */
static void video_cb(const void *data, unsigned w, unsigned h, size_t pitch)
{
   unsigned x, y;
   uint8_t dims[8];

   if(!data)
      return;
   for(x = 0; x < 4; x++)
   {
      dims[x]     = (uint8_t)(w >> (8 * x));
      dims[x + 4] = (uint8_t)(h >> (8 * x));
   }
   video_hash = fnv(video_hash, dims, sizeof(dims));
   for(y = 0; y < h; y++)
   {
      const uint32_t *row = (const uint32_t *)((const uint8_t *)data + y * pitch);
      for(x = 0; x < w; x++)
      {
         uint8_t px[4];
         px[0] = (uint8_t)row[x]; px[1] = (uint8_t)(row[x] >> 8);
         px[2] = (uint8_t)(row[x] >> 16); px[3] = (uint8_t)(row[x] >> 24);
         video_hash = fnv(video_hash, px, 4);
      }
   }
}

static void audio_cb(int16_t l, int16_t r) { (void)l; (void)r; }
static size_t audio_batch_cb(const int16_t *d, size_t n)
{
   audio_hash = fnv(audio_hash, d, n * 2 * sizeof(*d));
   return n;
}
static void input_poll_cb(void) { }
static int16_t input_state_cb(unsigned p, unsigned d, unsigned i, unsigned id)
{
   (void)p; (void)d; (void)i; (void)id;
   return 0;
}

struct core
{
   void *h;
   void (*init)(void);
   void (*deinit)(void);
   void (*set_environment)(retro_environment_t);
   void (*set_video_refresh)(retro_video_refresh_t);
   void (*set_audio_sample)(retro_audio_sample_t);
   void (*set_audio_sample_batch)(retro_audio_sample_batch_t);
   void (*set_input_poll)(retro_input_poll_t);
   void (*set_input_state)(retro_input_state_t);
   bool (*load_game)(const struct retro_game_info *);
   void (*unload_game)(void);
   void (*run)(void);
   size_t (*serialize_size)(void);
   bool (*serialize)(void *, size_t);
   bool (*unserialize)(const void *, size_t);
};

#define SYM(name) if(!(*(void **)&c->name = LOAD_SYM(c->h, "retro_" #name))) return 0

static int load_core(struct core *c, const char *path)
{
   if(!(c->h = LOAD_LIB(path)))
      return 0;
   SYM(init); SYM(deinit); SYM(set_environment); SYM(set_video_refresh);
   SYM(set_audio_sample); SYM(set_audio_sample_batch); SYM(set_input_poll);
   SYM(set_input_state); SYM(load_game); SYM(unload_game); SYM(run);
   SYM(serialize_size); SYM(serialize); SYM(unserialize);
   return 1;
}

/* Minimal V810 assembler for the test program. */
static uint8_t *asm_rom;
static uint32_t asm_pc;

static void emit16(uint32_t v)
{
   asm_rom[asm_pc]     = (uint8_t)v;
   asm_rom[asm_pc + 1] = (uint8_t)(v >> 8);
   asm_pc += 2;
}
/* Format I (reg1, reg2), II (imm5, reg2), V/VI (imm16 or disp16, reg1, reg2). */
static void op_i(unsigned op, unsigned r1, unsigned r2) { emit16((op << 10) | (r2 << 5) | r1); }
static void op_ii(unsigned op, int imm5, unsigned r2) { emit16((op << 10) | (r2 << 5) | (imm5 & 31)); }
static void op_v(unsigned op, uint32_t imm, unsigned r1, unsigned r2) { op_i(op, r1, r2); emit16(imm & 0xFFFF); }
/* Bcond with a 9-bit displacement from the branch itself. */
static uint32_t op_b(unsigned cond, uint32_t target)
{
   uint32_t at = asm_pc;
   emit16((4u << 13) | (cond << 9) | ((target - at) & 0x1FF));
   return at;
}
static void patch_b(uint32_t at, uint32_t target)
{
   uint32_t v = asm_rom[at] | (asm_rom[at + 1] << 8);
   v = (v & ~0x1FFu) | ((target - at) & 0x1FF);
   asm_rom[at]     = (uint8_t)v;
   asm_rom[at + 1] = (uint8_t)(v >> 8);
}

enum { MOV = 0x00, ADD = 0x01, JMP = 0x06, XOR = 0x0E, ADDI5 = 0x11, SHLI = 0x14, SHRI = 0x15,
   MOVEA = 0x28, ANDI = 0x2D, MOVHI = 0x2F, LDB = 0x30, LDH = 0x31, LDW = 0x33,
   STB = 0x34, STH = 0x35, STW = 0x37 };
enum { BR = 5, BNZ = 10 };

/* Pseudo-random ROM data plus a program that runs an xorshift loop of byte,
 * halfword and word loads and stores over WRAM, cartridge RAM, ROM and the
 * VIP framebuffer with the display on, and every 256 rounds waits for the
 * drawing to finish by polling XPSTTS (an idle loop). */
static void make_rom(uint8_t *rom, uint32_t seed)
{
   uint32_t s = seed, i, loop, skip, poll;

   for(i = 0; i < ROM_SIZE; i += 2)
   {
      s ^= s << 13; s ^= s >> 17; s ^= s << 5;
      rom[i]     = (uint8_t)s;
      rom[i + 1] = (uint8_t)(s >> 8);
   }
   asm_rom = rom;

   /* Reset vector: jump to the start of ROM. */
   asm_pc = ROM_SIZE - 16;
   op_v(MOVHI, 0x0700, 0, 1);
   op_i(JMP, 1, 0);

   asm_pc = 0;
   op_v(MOVHI, 0x0500, 0, 10);   /* r10 WRAM */
   op_v(MOVHI, 0x0600, 0, 22);   /* r22 cartridge RAM */
   op_v(MOVHI, 0x0700, 0, 23);   /* r23 ROM */
   op_v(MOVHI, 0x0006, 0, 19);   /* r19 - 0x800 = VIP registers (0x5F800) */
   op_v(MOVHI, 0x0001, 0, 26);   /* r26 right eye framebuffer offset */
   op_v(MOVHI, 0x0004, 0, 24);   /* r24 - 0x2800 = world attributes */
   op_v(MOVEA, seed & 0xFFFF, 0, 11);
   op_v(MOVEA, 0x0040, 0, 1);    /* world 31: END */
   op_v(STH, (uint32_t)(0xDBE0 - 0x10000), 24, 1);
   op_v(MOVEA, 0x0030, 0, 1);    /* BRTA/BRTB/BRTC */
   op_v(STH, 0x24 - 0x800, 19, 1);
   op_v(STH, 0x26 - 0x800, 19, 1);
   op_v(STH, 0x28 - 0x800, 19, 1);
   op_v(MOVEA, 0x0002, 0, 1);    /* display and drawing on */
   op_v(STH, 0x22 - 0x800, 19, 1);
   op_v(STH, 0x42 - 0x800, 19, 1);

   op_v(MOVHI, 0x0100, 0, 25);   /* r25 VSU: channel 1, one-sample pulse */
   op_v(MOVEA, 0x003F, 0, 1);
   op_v(STB, 0x000, 25, 1);
   op_v(MOVEA, 0x00FF, 0, 1);    /* volume, envelope */
   op_v(STB, 0x404, 25, 1);
   op_v(STB, 0x410, 25, 1);
   op_v(MOVEA, 0x0004, 0, 1);    /* frequency */
   op_v(STB, 0x40C, 25, 1);
   op_v(MOVEA, 0x0080, 0, 1);    /* on */
   op_v(STB, 0x400, 25, 1);

   loop = asm_pc;
   op_i(MOV, 11, 12); op_ii(SHLI, 13, 12); op_i(XOR, 12, 11);
   op_i(MOV, 11, 12); op_ii(SHRI, 17, 12); op_i(XOR, 12, 11);
   op_i(MOV, 11, 12); op_ii(SHLI, 5, 12);  op_i(XOR, 12, 11);

   op_v(ANDI, 0xFFF8, 11, 13); op_i(ADD, 10, 13);           /* WRAM */
   op_v(STW, 0, 13, 11); op_v(LDW, 0, 13, 14); op_i(ADD, 14, 15);
   op_v(STH, 4, 13, 15); op_v(STB, 6, 13, 11);
   op_v(LDH, 2, 13, 16); op_i(ADD, 16, 15);
   op_v(LDB, 7, 13, 17); op_i(ADD, 17, 15);

   op_v(ANDI, 0xFFFC, 11, 13); op_i(ADD, 23, 13);           /* ROM */
   op_v(LDW, 0, 13, 18); op_i(XOR, 18, 15);
   op_v(LDH, 2, 13, 16); op_i(ADD, 16, 15);

   op_v(ANDI, 0xFFFC, 11, 13); op_i(ADD, 22, 13);           /* cartridge RAM */
   op_v(STW, 0, 13, 15); op_v(LDH, 2, 13, 16); op_i(ADD, 16, 15);
   op_v(LDB, 1, 13, 17); op_i(XOR, 17, 15);

   op_v(ANDI, 0x3FFE, 11, 13);                              /* framebuffers */
   op_v(STH, 0, 13, 15); op_i(ADD, 26, 13); op_v(STH, 0, 13, 11);

   op_ii(ADDI5, 1, 27); op_v(ANDI, 0x00FF, 27, 28);
   skip = op_b(BNZ, 0);
   poll = asm_pc;                                            /* idle loop */
   op_v(LDH, (uint32_t)(0x40 - 0x800), 19, 21);
   op_v(ANDI, 0x000C, 21, 21);
   op_b(BNZ, poll);
   patch_b(skip, asm_pc);
   op_b(BR, loop);
}

/* Runs one CPU mode; returns 0 on a failed check. */
static int run_mode(struct core *c, const char *mode, uint32_t *out_video, uint32_t *out_state)
{
   static uint8_t rom[ROM_SIZE];
   struct retro_game_info info;
   uint32_t state_hash = 2166136261u;
   uint32_t replay_hash, replay_audio;
   size_t size;
   uint8_t *st, *st_short;
   int f, ok = 1;

   cpu_mode   = mode;
   video_hash = 2166136261u;
   make_rom(rom, 0x1234567u);

   c->set_environment(environ_cb);
   c->init();
   c->set_video_refresh(video_cb);
   c->set_audio_sample(audio_cb);
   c->set_audio_sample_batch(audio_batch_cb);
   c->set_input_poll(input_poll_cb);
   c->set_input_state(input_state_cb);

   memset(&info, 0, sizeof(info));
   info.path = "core_test.vb";
   info.data = rom;
   info.size = sizeof(rom);
   if(!c->load_game(&info))
   {
      printf("FAIL %s: load_game\n", mode);
      c->deinit();
      return 0;
   }

   size     = c->serialize_size();
   st       = (uint8_t *)malloc(size);
   st_short = (uint8_t *)malloc(size);

   for(f = 0; f < FRAMES; f++)
   {
      c->run();
      if((f % 10) == 9)
      {
         if(c->serialize_size() != size || !c->serialize(st, size))
         {
            printf("FAIL %s: serialize at frame %d\n", mode, f);
            ok = 0;
         }
         state_hash = fnv(state_hash, st, size);
      }
   }

   /* One byte short must fail. */
   if(c->serialize(st_short, size - 1))
   {
      printf("FAIL %s: serialize into a short buffer succeeded\n", mode);
      ok = 0;
   }

   /* Restore and replay: the same frames come out again. */
   c->serialize(st, size);
   video_hash = audio_hash = 2166136261u;
   for(f = 0; f < 10; f++)
      c->run();
   replay_hash  = video_hash;
   replay_audio = audio_hash;
   if(!c->unserialize(st, size))
   {
      printf("FAIL %s: unserialize\n", mode);
      ok = 0;
   }
   video_hash = audio_hash = 2166136261u;
   for(f = 0; f < 10; f++)
      c->run();
   if(video_hash != replay_hash || audio_hash != replay_audio)
   {
      printf("FAIL %s: replay after unserialize differs\n", mode);
      ok = 0;
   }

   *out_video = replay_hash;
   *out_state = state_hash;

   free(st);
   free(st_short);
   c->unload_game();
   c->deinit();
   return ok;
}

int main(int argc, char **argv)
{
   static const char *modes[] = { "fast", "accurate" };
   struct core c;
   FILE *golden = NULL;
   int print, failures = 0;
   unsigned i;

   if(argc < 3)
   {
      fprintf(stderr, "usage: %s <core> <golden file> | --print\n", argv[0]);
      return 2;
   }
   print = !strcmp(argv[2], "--print");
   if(!print && !(golden = fopen(argv[2], "r")))
   {
      fprintf(stderr, "cannot open %s\n", argv[2]);
      return 2;
   }
   memset(&c, 0, sizeof(c));
   if(!load_core(&c, argv[1]))
   {
      fprintf(stderr, "cannot load %s\n", argv[1]);
      return 2;
   }

   for(i = 0; i < sizeof(modes) / sizeof(modes[0]); i++)
   {
      uint32_t vh = 0, sh = 0;

      if(!run_mode(&c, modes[i], &vh, &sh))
         failures++;

      if(print)
         printf("%s %08lx %08lx\n", modes[i], (unsigned long)vh, (unsigned long)sh);
      else
      {
         char name[32];
         unsigned long gv, gs;

         if(fscanf(golden, "%31s %lx %lx", name, &gv, &gs) != 3 || strcmp(name, modes[i])
               || gv != (unsigned long)vh || gs != (unsigned long)sh)
         {
            printf("FAIL %s: %08lx %08lx\n", modes[i], (unsigned long)vh, (unsigned long)sh);
            failures++;
         }
         else
            printf("ok   %s\n", modes[i]);
      }
   }

   /* The core stays loaded until exit: unloading it would orphan buffers
    * its globals still hold, which LeakSanitizer reports. */
   if(golden)
      fclose(golden);
   return failures ? 1 : 0;
}
