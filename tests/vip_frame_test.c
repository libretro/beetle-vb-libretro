/* VIP frame regression test.
 *
 * Drives mednafen/vb/vip.c through its public API with no ROM: fills VRAM,
 * world/OAM/column tables and registers from a fixed PRNG, runs frames in
 * every 3D mode and hashes the output surface. The hashes must match
 * vip_frame_test_<bpp>.txt exactly.
 *
 * VLI/HLI also run at prescale 2 and 5 (HLI's > 4 path). The libretro core
 * fixes vb.liprescale at 1, but vip.c supports any.
 *
 *   vip_frame_test <golden file>          check
 *   vip_frame_test --print                print hashes */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mednafen/vb/vb.h"
#include "mednafen/vb/vip.h"

/* Large enough for VLI/HLI at the prescales tested below. */
#define SURF_W 1536
#define SURF_H 2240
#define FRAMES 8

static int exit_loop;

void VB_SetEvent(const int type, const v810_timestamp_t next_timestamp) { (void)type; (void)next_timestamp; }
void VBIRQ_Assert(int source, bool assert) { (void)source; (void)assert; }
void VB_ExitLoop(void) { exit_loop = 1; }
int MDFNSS_StateAction(void *sm, int load, int data_only, SFORMAT *sf, const char *name, bool optional)
{
   (void)sm; (void)load; (void)data_only; (void)sf; (void)name; (void)optional;
   return 1;
}

static uint32 rng_state;

static uint32 rng(void)
{
   rng_state ^= rng_state << 13;
   rng_state ^= rng_state >> 17;
   rng_state ^= rng_state << 5;
   return rng_state;
}

static void reg_w(uint32 reg, uint16 v)
{
   VIP_Write16(0, 0x5F800 + reg, v);
}

static int uniform_column_table;

static void fill_vram(void)
{
   uint32 a;
   int w, last;

   /* CHR through the linear mirror; a quarter of the character rows empty. */
   for(a = 0; a < 0x8000; a += 2)
      VIP_Write16(0, 0x78000 + a, (rng() & 3) ? (uint16)rng() : 0);

   for(a = 0x20000; a < 0x40000; a += 2)
      VIP_Write16(0, a, (uint16)rng());

   /* One repeat count for every column: one brightness table per frame. */
   if(uniform_column_table)
   {
      uint16 ct = (uint16)((rng() & 0x0F00) | 0x00FF);

      for(a = 0x3DC00; a < 0x3E000; a += 2)
         VIP_Write16(0, a, ct);
   }

   /* Worlds 31..last are live, the one below ends the list. */
   last = (int)(rng() % 24);
   for(w = 31; w >= 0; w--)
   {
      uint32 base = 0x3D800 + w * 0x20;
      uint16 head = (uint16)rng() & ~0x40;

      if(w < last)
         head |= 0x40;
      VIP_Write16(0, base, head);
      /* Window height mostly covering the screen. */
      VIP_Write16(0, base + 16, (uint16)(rng() % 260));
   }
}

static void set_regs(int display_on)
{
   int i;

   for(i = 0; i < 4; i++)
   {
      reg_w(0x60 + i * 2, (uint16)rng());
      reg_w(0x68 + i * 2, (uint16)rng());
      reg_w(0x48 + i * 2, (uint16)(rng() & 0x3FF));
   }
   /* Short brightness periods, so the column table's repeat counts change
    * the brightness from one 4-column group to the next. */
   reg_w(0x24, (uint16)(rng() & 0x0F));
   reg_w(0x26, (uint16)(rng() & 0x0F));
   reg_w(0x28, (uint16)(rng() & 0x0F));
   reg_w(0x2A, (uint16)(rng() & 0x07));
   reg_w(0x70, (uint16)rng());
   reg_w(0x2E, 0);
   reg_w(0x22, display_on ? 0x0002 : 0x0000);
   reg_w(0x42, 0x0002);
}

/* Hashes pixel values low byte first, so the hashes match on any endianness. */
static uint32 hash_surface(const struct MDFN_Surface *s, uint32 h)
{
   size_t n = (size_t)s->pitchinpix * s->h;
   size_t i;
   unsigned b;

   for(i = 0; i < n; i++)
   {
      uint32 v = s->pixels16 ? s->pixels16[i] : s->pixels[i];

      for(b = 0; b < s->format.bpp; b += 8)
         h = (h ^ ((v >> b) & 0xFF)) * 16777619u;
   }
   return h;
}

struct test_config
{
   const char *name;
   uint32 mode;
   int reverse;
   uint32 prescale;
   uint32 separation;
   uint32 lcolor, rcolor;
   int uniform;
};

static const struct test_config configs[] =
{
   { "anaglyph",       VB3DMODE_ANAGLYPH,   0, 1, 0,  0xFF0000, 0x0000FF, 0 },
   { "anaglyph_slow",  VB3DMODE_ANAGLYPH,   0, 1, 0,  0xFF4000, 0x40FFFF, 0 },
   { "cscope",         VB3DMODE_CSCOPE,     0, 1, 0,  0xFF0000, 0x0000FF, 0 },
   { "cscope_rev",     VB3DMODE_CSCOPE,     1, 1, 0,  0xFF0000, 0x0000FF, 0 },
   { "sbs",            VB3DMODE_SIDEBYSIDE, 0, 1, 0,  0xFF0000, 0x0000FF, 0 },
   { "sbs_rev_sep",    VB3DMODE_SIDEBYSIDE, 1, 1, 37, 0xFF0000, 0x0000FF, 0 },
   { "vli",            VB3DMODE_VLI,        0, 1, 0,  0xFF0000, 0x0000FF, 0 },
   { "vli_rev",        VB3DMODE_VLI,        1, 1, 0,  0xFF0000, 0x0000FF, 0 },
   { "hli",            VB3DMODE_HLI,        0, 1, 0,  0xFF0000, 0x0000FF, 0 },
   { "hli_rev",        VB3DMODE_HLI,        1, 1, 0,  0xFF0000, 0x0000FF, 0 },
   { "vli_ps2",        VB3DMODE_VLI,        0, 2, 0,  0xFF0000, 0x0000FF, 0 },
   { "hli_rev_ps2",    VB3DMODE_HLI,        1, 2, 0,  0xFF0000, 0x0000FF, 0 },
   { "hli_ps5",        VB3DMODE_HLI,        0, 5, 0,  0xFF0000, 0x0000FF, 0 },
   { "anaglyph_uni",   VB3DMODE_ANAGLYPH,   0, 1, 0,  0xFF0000, 0x0000FF, 1 },
   { "anaglyph_2d",    VB3DMODE_ANAGLYPH,   0, 1, 0,  0xFFFFFF, 0x000000, 0 },
   { "anaglyph_2d_uni",VB3DMODE_ANAGLYPH,   0, 1, 0,  0xFFFFFF, 0x000000, 1 },
   { "anaglyph_rev_2d",VB3DMODE_ANAGLYPH,   1, 1, 0,  0xFFFFFF, 0x000000, 1 }
};

static uint32 run_config(const struct test_config *c, int instant, struct MDFN_Surface *surf)
{
   EmulateSpecStruct espec;
   uint32 h = 2166136261u;
   int frame;

   rng_state = 0x9E3779B9u ^ (c->mode * 977u) ^ (c->prescale << 8) ^ c->separation;
   if(c->uniform || !c->rcolor)
      rng_state ^= (c->uniform << 4) ^ (c->rcolor ? 0 : 0x55u) ^ ((uint32)c->reverse << 12);
   uniform_column_table = c->uniform;

   VIP_Init();
   VIP_Power();
   VIP_SetInstantDisplayHack(instant);
   VIP_SetAllowDrawSkip(1);
   VIP_SetParallaxDisable(0);
   VIP_SetDefaultColor(0xFFC080);
   VIP_SetAnaglyphColors(c->lcolor, c->rcolor);
   VIP_Set3DMode(c->mode, c->reverse, c->prescale, c->separation);

   fill_vram();
   set_regs(1);

   memset(&espec, 0, sizeof(espec));
   espec.surface = surf;

   for(frame = 0; frame < FRAMES; frame++)
   {
      v810_timestamp_t ts = 0;

      espec.VideoFormatChanged = (frame == 0);
      VIP_StartFrame(&espec);

      /* Change state between frames: new tile data and palettes, and one
       * frame with the display off. */
      if(frame == 3)
         reg_w(0x22, 0x0000);
      else if(frame == 4)
         reg_w(0x22, 0x0002);
      if(frame & 1)
         fill_vram();
      else
         set_regs(frame != 3);

      exit_loop = 0;
      while(!exit_loop)
      {
         ts += 1000;
         VIP_Update(ts);
      }
      VIP_ResetTS();

      h ^= (uint32)espec.DisplayRect.w * 31u + (uint32)espec.DisplayRect.h;
      h = hash_surface(surf, h);
   }
   return h;
}

int main(int argc, char **argv)
{
   struct MDFN_Surface surf;
   void *pix;
   FILE *golden = NULL;
   int print = (argc > 1 && !strcmp(argv[1], "--print"));
   int failures = 0;
   unsigned i;
   int instant;

   if(!print)
   {
      if(argc < 2 || !(golden = fopen(argv[1], "r")))
      {
         fprintf(stderr, "usage: %s <golden file> | --print\n", argv[0]);
         return 2;
      }
   }

   memset(&surf, 0, sizeof(surf));
#if defined(WANT_16BPP)
   surf.format.bpp = 16;
#else
   surf.format.bpp = 32;
#endif
   surf.format.colorspace = MDFN_COLORSPACE_RGB;
   surf.format.Rshift     = 16;
   surf.format.Gshift     = 8;
   surf.format.Bshift     = 0;
   surf.format.Ashift     = 24;
   surf.w                 = SURF_W;
   surf.h                 = SURF_H;
   surf.pitchinpix        = SURF_W;

   if(!(pix = calloc(1, (size_t)SURF_W * SURF_H * (surf.format.bpp / 8))))
      return 2;
#if defined(WANT_16BPP)
   surf.pixels16 = (uint16 *)pix;
#else
   surf.pixels   = (uint32 *)pix;
#endif

   for(i = 0; i < sizeof(configs) / sizeof(configs[0]); i++)
   {
      for(instant = 0; instant < 2; instant++)
      {
         char name[64];
         uint32 h = run_config(&configs[i], instant, &surf);

         sprintf(name, "%s%s", configs[i].name, instant ? "_instant" : "");

         if(print)
            printf("%s %08lx\n", name, (unsigned long)h);
         else
         {
            char gname[64];
            unsigned long gh;

            if(fscanf(golden, "%63s %lx", gname, &gh) != 2 || strcmp(gname, name) || gh != (unsigned long)h)
            {
               printf("FAIL %s: %08lx\n", name, (unsigned long)h);
               failures++;
            }
            else
               printf("ok   %s\n", name);
         }
      }
   }

   free(pix);
   if(golden)
      fclose(golden);
   return failures ? 1 : 0;
}
