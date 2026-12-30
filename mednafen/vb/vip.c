/* Mednafen - Multi-system Emulator
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

#include <math.h>

#include <retro_inline.h>

#include "vb.h"
#include "vip.h"

#include "../math_ops.h"
#include "../masmem.h"
#include "../state_helpers.h"

static uint8 FB[2][2][0x6000];
static uint16 CHR_RAM[0x8000 / sizeof(uint16)];
static uint16 DRAM[0x20000 / sizeof(uint16)];

/* Helper functions for the V810 VIP RAM read/write handlers.
 *  "Memory Array 16 (Write/Read) (16/8)" */
#define VIP__GETP16(array, address) ( (uint16 *)&((uint8 *)(array))[(address)] )

#ifdef MSB_FIRST
#define VIP__GETP8(array, address) ( &((uint8 *)(array))[(address) ^ 1] )
#else
#define VIP__GETP8(array, address) ( &((uint8 *)(array))[(address)] )
#endif

static INLINE void VIP_MA16W16(uint16 *array, const uint32 v810_address, const uint16 value)
{
   *(VIP__GETP16(array, v810_address)) = value;
}

static INLINE uint16 VIP_MA16R16(uint16 *array, const uint32 v810_address)
{
   return *(VIP__GETP16(array, v810_address));
}

static INLINE void VIP_MA16W8(uint16 *array, const uint32 v810_address, const uint8 value)
{
   *(VIP__GETP8(array, v810_address)) = value;
}

static INLINE uint8 VIP_MA16R8(uint16 *array, const uint32 v810_address)
{
   return *(VIP__GETP8(array, v810_address));
}


#define INT_SCAN_ERR	0x0001
#define INT_LFB_END	0x0002
#define INT_RFB_END	0x0004
#define INT_GAME_START	0x0008
#define INT_FRAME_START	0x0010

#define INT_SB_HIT	0x2000
#define INT_XP_END	0x4000
#define INT_TIME_ERR	0x8000

static uint16 InterruptPending;
static uint16 InterruptEnable;

static uint8 BRTA, BRTB, BRTC, REST;
static uint8 Repeat;

static void CopyFBColumnToTarget_Anaglyph(void) NO_INLINE;
static void CopyFBColumnToTarget_AnaglyphSlow(void) NO_INLINE;
static void CopyFBColumnToTarget_CScope(void) NO_INLINE;
static void CopyFBColumnToTarget_SideBySide(void) NO_INLINE;
static void CopyFBColumnToTarget_VLI(void) NO_INLINE;
static void CopyFBColumnToTarget_HLI(void) NO_INLINE;
static void (*CopyFBColumnToTarget)(void) = NULL;
static uint32 VB3DMode;
static uint32 VB3DReverse;
static uint32 VBPrescale;
static uint32 VBSBS_Separation;
static uint32 HLILUT[256];
static uint32 ColorLUT[2][256];
static int32 BrightnessCache[4];
static uint32 BrightCLUT[2][4];

static double ColorLUTNoGC[2][256][3];
static uint32 AnaSlowColorLUT[256][256];

/* A few settings: */
static bool InstantDisplayHack;
static bool AllowDrawSkip;

static bool VidSettingsDirty;
static bool ParallaxDisabled;
static uint32 Anaglyph_Colors[2];
static uint32 Default_Color;

static void MakeColorLUT(void)
{
   unsigned lr, i, l_b, r_b;

   for(lr = 0; lr < 2; lr++)
   {
      for(i = 0; i < 256; i++)
      {
         double prod    = (double)i / 255;
         double r       = prod; 
         double g       = prod; 
         double b       = prod;
         /* TODO: Use correct gamma curve, instead of approximation. */
         double r_prime = pow(r, 1.0 / 2.2);
         double g_prime = pow(g, 1.0 / 2.2);
         double b_prime = pow(b, 1.0 / 2.2);

         switch(VB3DMode)
         {
            case VB3DMODE_ANAGLYPH:
               r_prime = r_prime * ((Anaglyph_Colors[lr ^ VB3DReverse] >> 16) & 0xFF) / 255;
               g_prime = g_prime * ((Anaglyph_Colors[lr ^ VB3DReverse] >> 8) & 0xFF) / 255;
               b_prime = b_prime * ((Anaglyph_Colors[lr ^ VB3DReverse] >> 0) & 0xFF) / 255;
               break;
            default:
               r_prime = r_prime * ((Default_Color >> 16) & 0xFF) / 255;
               g_prime = g_prime * ((Default_Color >> 8) & 0xFF) / 255;
               b_prime = b_prime * ((Default_Color >> 0) & 0xFF) / 255;
               break;
         }
         ColorLUTNoGC[lr][i][0] = pow(r_prime, 2.2 / 1.0);
         ColorLUTNoGC[lr][i][1] = pow(g_prime, 2.2 / 1.0);
         ColorLUTNoGC[lr][i][2] = pow(b_prime, 2.2 / 1.0);

         ColorLUT[lr][i] = MAKECOLOR((int)(r_prime * 255), (int)(g_prime * 255), (int)(b_prime * 255), 0);
      }
   }

   /* Anaglyph slow-mode LUT calculation */
   for(l_b = 0; l_b < 256; l_b++)
   {
      for(r_b = 0; r_b < 256; r_b++)
      {
         double r_prime, g_prime, b_prime;
         double r = ColorLUTNoGC[0][l_b][0] + ColorLUTNoGC[1][r_b][0];
         double g = ColorLUTNoGC[0][l_b][1] + ColorLUTNoGC[1][r_b][1];
         double b = ColorLUTNoGC[0][l_b][2] + ColorLUTNoGC[1][r_b][2];

         if(r > 1.0)
            r = 1.0;
         if(g > 1.0)
            g = 1.0;
         if(b > 1.0)
            b = 1.0;

         r_prime = pow(r, 1.0 / 2.2);
         g_prime = pow(g, 1.0 / 2.2);
         b_prime = pow(b, 1.0 / 2.2);

         AnaSlowColorLUT[l_b][r_b] = MAKECOLOR(((int)(r_prime * 255)), ((int)(g_prime * 255)), ((int)(b_prime * 255)), 0);
      }
   }
}

static void RecalcBrightnessCache(void)
{
   unsigned i, lr;
   int32 CumulativeTime = (BRTA + 1 + BRTB + 1 + BRTC + 1 + REST + 1) + 1;
   int32 MaxTime = 128;

   BrightnessCache[0] = 0;
   BrightnessCache[1] = 0;
   BrightnessCache[2] = 0;
   BrightnessCache[3] = 0;

   for(i = 0; i < Repeat + 1; i++)
   {
      int32 btemp[4];

      if((i * CumulativeTime) >= MaxTime)
         break;

      btemp[1] = (i * CumulativeTime) + BRTA;
      if(btemp[1] > MaxTime)
         btemp[1] = MaxTime;
      btemp[1] -= (i * CumulativeTime);
      if(btemp[1] < 0)
         btemp[1] = 0;


      btemp[2] = (i * CumulativeTime) + BRTA + 1 + BRTB;
      if(btemp[2] > MaxTime)
         btemp[2] = MaxTime;
      btemp[2] -= (i * CumulativeTime) + BRTA + 1;
      if(btemp[2] < 0)
         btemp[2] = 0;

      btemp[3] = (i * CumulativeTime) + BRTA + BRTB + BRTC + 1;
      if(btemp[3] > MaxTime)
         btemp[3] = MaxTime;
      btemp[3] -= (i * CumulativeTime) + 1;
      if(btemp[3] < 0)
         btemp[3] = 0;

      BrightnessCache[1] += btemp[1];
      BrightnessCache[2] += btemp[2];
      BrightnessCache[3] += btemp[3];
   }

   for(i = 0; i < 4; i++)
      BrightnessCache[i] = 255 * BrightnessCache[i] / MaxTime;

   for(lr = 0; lr < 2; lr++)
      for(i = 0; i < 4; i++)
         BrightCLUT[lr][i] = ColorLUT[lr][BrightnessCache[i]];
}

static void Recalc3DModeStuff(bool non_rgb_output)
{
   switch(VB3DMode)
   {
      default: 
         CopyFBColumnToTarget = CopyFBColumnToTarget_Anaglyph;
         if(((Anaglyph_Colors[0] & 0xFF) && (Anaglyph_Colors[1] & 0xFF)) ||
               ((Anaglyph_Colors[0] & 0xFF00) && (Anaglyph_Colors[1] & 0xFF00)) ||
               ((Anaglyph_Colors[0] & 0xFF0000) && (Anaglyph_Colors[1] & 0xFF0000)) ||
               non_rgb_output)
            CopyFBColumnToTarget = CopyFBColumnToTarget_AnaglyphSlow;
         break;

      case VB3DMODE_CSCOPE:
         CopyFBColumnToTarget = CopyFBColumnToTarget_CScope;
         break;

      case VB3DMODE_SIDEBYSIDE:
         CopyFBColumnToTarget = CopyFBColumnToTarget_SideBySide;
         break;

      case VB3DMODE_VLI:
         CopyFBColumnToTarget = CopyFBColumnToTarget_VLI;
         break;

      case VB3DMODE_HLI:
         CopyFBColumnToTarget = CopyFBColumnToTarget_HLI;
         break;
   }
   RecalcBrightnessCache();
}

void VIP_Set3DMode(uint32 mode, bool reverse, uint32 prescale, uint32 sbs_separation)
{
   uint32_t p;

   VB3DMode         = mode;
   VB3DReverse      = reverse ? 1 : 0;
   VBPrescale       = prescale;
   VBSBS_Separation = sbs_separation;

   VidSettingsDirty = true;

   /* HLILUT packs 4 * prescale 2-bit pixels into 32 bits; the HLI path only
    * reads it for prescale <= 4. */
   for(p = 0; prescale <= 4 && p < 256; p++)
   {
      unsigned i, ps, shifty;
      uint8 s[4];
      uint32 v   = 0;

      s[0] = (p >> 0) & 0x3;
      s[1] = (p >> 2) & 0x3;
      s[2] = (p >> 4) & 0x3;
      s[3] = (p >> 6) & 0x3;

      for(i = 0, shifty = 0; i < 4; i++)
      {
         for(ps = 0; ps < prescale; ps++)
         {
            v |= s[i] << shifty;
            shifty += 2;
         }
      }

      HLILUT[p] = v;
   }
}

void VIP_SetParallaxDisable(bool disabled)
{
   ParallaxDisabled = disabled;
}

void VIP_SetDefaultColor(uint32 default_color)
{
   Default_Color = default_color;

   VidSettingsDirty = true;
}


void VIP_SetAnaglyphColors(uint32 lcolor, uint32 rcolor)
{
   Anaglyph_Colors[0] = lcolor;
   Anaglyph_Colors[1] = rcolor;

   VidSettingsDirty = true;
}

void VIP_SetInstantDisplayHack(bool val)
{
   InstantDisplayHack = val;
}

void VIP_SetAllowDrawSkip(bool val)
{
   AllowDrawSkip = val;
}


static uint16 FRMCYC;

static uint16 DPCTRL;
static bool DisplayActive;

#define XPCTRL_XP_RST	0x0001
#define XPCTRL_XP_EN	0x0002
static uint16 XPCTRL;
static uint16 SBCMP;	/* Derived from XPCTRL */

static uint16 SPT[4];	/* SPT0~SPT3, 5f848~5f84e */

/* Half a character row (four 2-bit pixels, one byte of CHR data) drawn in one
 * go: PLT_RowMask is 0xFF per opaque pixel, *_Row the palette value there, both
 * in store order and indexed [hflip][byte]. Flipped, the high byte comes first
 * and its pixels run from bit 6 down. */
static uint8 PLT_RowMask[2][256][4];

static void Build_PLT_Row(uint8 row[2][256][4], uint8 mask[2][256][4], const uint8 *cache)
{
   unsigned f, b, i;
   for(f = 0; f < 2; f++)
      for(b = 0; b < 256; b++)
         for(i = 0; i < 4; i++)
         {
            unsigned px = (b >> (f ? (6 - i * 2) : (i * 2))) & 3;
            row[f][b][i] = px ? cache[px] : 0;
            if(mask)
               mask[f][b][i] = px ? 0xFF : 0;
         }
}

static uint16 GPLT[4];
static uint8 GPLT_Cache[4][4];
static uint8 GPLT_Row[4][2][256][4];

static void Recalc_GPLT_Cache(int which)
{
   unsigned i;
   for(i = 0; i < 4; i++)
      GPLT_Cache[which][i] = (GPLT[which] >> (i * 2)) & 3;
   Build_PLT_Row(GPLT_Row[which], NULL, GPLT_Cache[which]);
}

static uint16 JPLT[4];
static uint8 JPLT_Row[4][2][256][4];

static void Recalc_JPLT_Cache(int which)
{
   uint8 cache[4];
   unsigned i;
   for(i = 0; i < 4; i++)
      cache[i] = (JPLT[which] >> (i * 2)) & 3;
   Build_PLT_Row(JPLT_Row[which], NULL, cache);
}


static uint16 BKCOL;

static int32 last_ts;

static int32 Column;
static int32 ColumnCounter;

static int32 DisplayRegion;
static bool DisplayFB;

static int32 GameFrameCounter;

static int32 DrawingCounter;
static bool DrawingActive;
static bool DrawingFB;
static uint32 DrawingBlock;
static int32 SB_Latch;
static int32 SBOUT_InactiveTime;

static void CheckIRQ(void)
{
   VBIRQ_Assert(VBIRQ_SOURCE_VIP, (bool)(InterruptEnable & InterruptPending));
}


bool VIP_Init(void)
{
   InstantDisplayHack = false;
   AllowDrawSkip = false;
   ParallaxDisabled = false;
   Anaglyph_Colors[0] = 0xFF0000;
   Anaglyph_Colors[1] = 0x0000FF;
   VB3DMode = VB3DMODE_ANAGLYPH;
   Default_Color = 0xFFFFFF;
   VB3DReverse = 0;
   VBPrescale = 1;
   VBSBS_Separation = 0;

   VidSettingsDirty = true;

   {
      static const uint8 opaque[4] = { 0, 0xFF, 0xFF, 0xFF };
      uint8 scratch[2][256][4];
      Build_PLT_Row(scratch, PLT_RowMask, opaque);
   }

   return(true);
}

void VIP_Power(void)
{
   unsigned i;

   Repeat = 0;
   SB_Latch = 0;
   SBOUT_InactiveTime = -1;
   last_ts = 0;

   Column = 0;
   ColumnCounter = 259;

   DisplayRegion = 0;
   DisplayFB = 0;

   GameFrameCounter = 0;

   DrawingCounter = 0;
   DrawingActive = false;
   DrawingFB = 0;
   DrawingBlock = 0;

   DPCTRL = 2;
   DisplayActive = false;



   memset(FB, 0, 0x6000 * 2 * 2);
   memset(CHR_RAM, 0, 0x8000);
   memset(DRAM, 0, 0x20000);

   InterruptPending = 0;
   InterruptEnable = 0;

   BRTA = 0;
   BRTB = 0;
   BRTC = 0;
   REST = 0;

   FRMCYC = 0;

   XPCTRL = 0;
   SBCMP = 0;

   for(i = 0; i < 4; i++)
   {
      SPT[i] = 0;
      GPLT[i] = 0;
      JPLT[i] = 0;

      Recalc_GPLT_Cache(i);
      Recalc_JPLT_Cache(i);
   }

   BKCOL = 0;
}

static INLINE uint16 ReadRegister(int32 timestamp, uint32 A)
{
   uint16_t ret = 0;

   switch(A & 0xFE)
   {
      case 0x00:
         ret = InterruptPending;
         break;

      case 0x02:
         ret = InterruptEnable;
         break;

      case 0x20:
         ret = DPCTRL & 0x702;
         if((DisplayRegion & 1) && DisplayActive)
         {
            unsigned int DPBSY = 1 << ((DisplayRegion >> 1) & 1);

            if(DisplayFB)
               DPBSY <<= 2;

            ret |= DPBSY << 2;
         }
#if 0
         if(!(DisplayRegion & 1))	/* FIXME? (Had to do it this way for Galactic Pinball...) */
#endif
         ret |= 1 << 6;
         /* FCLK: high until the left image has been shown, low through the right. */
         if(!(DisplayRegion & 2))
            ret |= 1 << 7;
         break;

         /* Note: Upper bits of BRTA, BRTB, BRTC, and REST(?) are 0 when read(on real hardware) */
      case 0x24:
         ret = BRTA;
         break;

      case 0x26:
         ret = BRTB;
         break;

      case 0x28:
         ret = BRTC;
         break;

      case 0x2A:
         ret = REST;
         break;

      case 0x30:
         ret = 0xFFFF;
         break;

      case 0x40:
         ret = XPCTRL & 0x2;
         if(DrawingActive)
         {
            ret |= (1 + DrawingFB) << 2;
         }
         if(timestamp < SBOUT_InactiveTime)
         {
            ret |= 0x8000;
            ret |= /*DrawingBlock*/SB_Latch << 8;
         }
         break;     /* XPSTTS, read-only */

      case 0x44:
         ret = 2;	/* VIP version.  2 is a known valid version, while the validity of other numbers is unknown, so we'll just go with 2. */
         break;

      case 0x48:
      case 0x4a:
      case 0x4c:
      case 0x4e:
         ret = SPT[(A >> 1) & 3];
         break;

      case 0x60:
      case 0x62:
      case 0x64:
      case 0x66:
         ret = GPLT[(A >> 1) & 3];
         break;

      case 0x68:
      case 0x6a:
      case 0x6c:
      case 0x6e:
         ret = JPLT[(A >> 1) & 3];
         break;

      case 0x70:
         ret = BKCOL;
         break;
   }

   return(ret);
}

static INLINE void WriteRegister(int32 timestamp, uint32 A, uint16 V)
{
   switch(A & 0xFE)
   {
      case 0x00:
         break; /* Interrupt pending, read-only */
      case 0x02:
         InterruptEnable = V & 0xE01F;
         CheckIRQ();
         break;
      case 0x04:
         InterruptPending &= ~V;
         CheckIRQ();
         break;

      case 0x20:
         break; /* Display control, read-only. */

      case 0x22:
         DPCTRL = V & (0x703); /* Display-control, write-only */
         if(V & 1)
         {
            DisplayActive = false;
            InterruptPending &= ~(INT_TIME_ERR | INT_FRAME_START | INT_GAME_START | INT_RFB_END | INT_LFB_END | INT_SCAN_ERR);
            CheckIRQ();
         }
         break;

      case 0x24:
         BRTA = V & 0xFF;	/* BRTA */
         RecalcBrightnessCache();
         break;

      case 0x26:
         BRTB = V & 0xFF;	/* BRTB */
         RecalcBrightnessCache();
         break;

      case 0x28:
         BRTC = V & 0xFF;	/* BRTC */
         RecalcBrightnessCache();
         break;

      case 0x2A:
         REST = V & 0xFF;	/* REST */
         RecalcBrightnessCache();
         break;

      case 0x2E:
         FRMCYC = V & 0xF;	/* FRMCYC, write-only? */
         break;

      case 0x30:
         break;	/* CTA, read-only( */

      case 0x40:
         break;	/* XPSTTS, read-only */

      case 0x42:
         XPCTRL = V & 0x0002;	/* XPCTRL, write-only */
         SBCMP = (V >> 8) & 0x1F;

         if(V & 1)
         {
            DrawingFB         = DisplayFB;
            DisplayFB        ^= 1;
            DrawingActive     = 0;
            DrawingCounter    = 0;
            InterruptPending &= ~(INT_SB_HIT | INT_XP_END | INT_TIME_ERR);
            CheckIRQ();
         }
         break;

      case 0x44:
         break;	/* Version Control, read-only? */

      case 0x48:
      case 0x4a:
      case 0x4c:
      case 0x4e:
         SPT[(A >> 1) & 3] = V & 0x3FF;
         break;

      case 0x60:
      case 0x62: 
      case 0x64:
      case 0x66:
         GPLT[(A >> 1) & 3] = V & 0xFC;
         Recalc_GPLT_Cache((A >> 1) & 3);
         break;

      case 0x68:
      case 0x6a:
      case 0x6c:
      case 0x6e:
         JPLT[(A >> 1) & 3] = V & 0xFC;
         Recalc_JPLT_Cache((A >> 1) & 3);
         break;

      case 0x70:
         BKCOL = V & 0x3;
         break;
   }
}

/* Don't update the VIP state on reads/writes, 
 * the event system will update it with enough precision 
 * as far as VB software cares.
 */

uint8 VIP_Read8(int32 timestamp, uint32 A)
{
   switch(A >> 16)
   {
      case 0x0:
      case 0x1:
         if((A & 0x7FFF) >= 0x6000)
            return VIP_MA16R8(CHR_RAM, (A & 0x1FFF) | ((A >> 2) & 0x6000));
         return FB[(A >> 15) & 1][(A >> 16) & 1][A & 0x7FFF];
      case 0x2:
      case 0x3:
         return VIP_MA16R8(DRAM, A & 0x1FFFF);
      case 0x4:
      case 0x5:
         if(A >= 0x5E000)
            return ReadRegister(timestamp, A);
         break;
      case 0x6:
         break;

      case 0x7:
         if(A >= 0x8000)
            return VIP_MA16R8(CHR_RAM, A & 0x7FFF);
         break;
      default:
         break;
   }

   return 0;
}

/* The latest timestamp up to which XPSTTS cannot change without an event:
 * its SBOUT bit flips at SBOUT_InactiveTime (idle-loop skip, libretro.cpp). */
int32 VIP_PollLimit(int32 timestamp)
{
   return timestamp < SBOUT_InactiveTime ? SBOUT_InactiveTime : INT32_MAX;
}

uint16 VIP_Read16(int32 timestamp, uint32 A)
{
   switch(A >> 16)
   {
      case 0x0:
      case 0x1:
         if((A & 0x7FFF) >= 0x6000)
            return VIP_MA16R16(CHR_RAM, (A & 0x1FFF) | ((A >> 2) & 0x6000));
         return LoadU16_LE((uint16 *)&FB[(A >> 15) & 1][(A >> 16) & 1][A & 0x7FFF]);
      case 0x2:
      case 0x3:
         return VIP_MA16R16(DRAM, A & 0x1FFFF);
      case 0x4:
      case 0x5: 
         if(A >= 0x5E000)
            return ReadRegister(timestamp, A);
         break;
      case 0x6:
         break;
      case 0x7:
         if(A >= 0x8000)
            return VIP_MA16R16(CHR_RAM, A & 0x7FFF);
         break;
      default:
         break;
   }

   return 0;
}

void VIP_Write8(int32 timestamp, uint32 A, uint8 V)
{
   switch(A >> 16)
   {
      case 0x0:
      case 0x1:
         if((A & 0x7FFF) >= 0x6000)
            VIP_MA16W8(CHR_RAM, (A & 0x1FFF) | ((A >> 2) & 0x6000), V);
         else
            FB[(A >> 15) & 1][(A >> 16) & 1][A & 0x7FFF] = V;
         break;

      case 0x2:
      case 0x3:
         VIP_MA16W8(DRAM, A & 0x1FFFF, V);
         break;

      case 0x4:
      case 0x5:
         if(A >= 0x5E000)
            WriteRegister(timestamp, A, V);
         break;

      case 0x6:
         break;

      case 0x7:
         if(A >= 0x8000)
            VIP_MA16W8(CHR_RAM, A & 0x7FFF, V);
         break;
   }
}

void VIP_Write16(int32 timestamp, uint32 A, uint16 V)
{
   switch(A >> 16)
   {
      case 0x0:
      case 0x1:
         if((A & 0x7FFF) >= 0x6000)
            VIP_MA16W16(CHR_RAM, (A & 0x1FFF) | ((A >> 2) & 0x6000), V);
         else
            StoreU16_LE((uint16 *)&FB[(A >> 15) & 1][(A >> 16) & 1][A & 0x7FFF], V);
         break;

      case 0x2:
      case 0x3:
         VIP_MA16W16(DRAM, A & 0x1FFFF, V);
         break;
      case 0x4:
      case 0x5:
         if(A >= 0x5E000)
            WriteRegister(timestamp, A, V);
         break;
      case 0x6:
         break;
      case 0x7:
         if(A >= 0x8000)
            VIP_MA16W16(CHR_RAM, A & 0x7FFF, V);
         break;
   }
}

static struct MDFN_Surface *surface;

/* The libretro surface holds 16-bit pixels in pixels16 on WANT_16BPP builds,
 * 32-bit pixels in pixels otherwise. */
#if defined(WANT_16BPP)
typedef uint16 vb_pixel;
#define VB_SURFACE_PIXELS(s) ((s)->pixels16)
#else
typedef uint32 vb_pixel;
#define VB_SURFACE_PIXELS(s) ((s)->pixels)
#endif
static bool skip;

void VIP_StartFrame(EmulateSpecStruct *espec)
{
   if(espec->VideoFormatChanged || VidSettingsDirty)
   {
      MakeColorLUT();
      Recalc3DModeStuff(espec->surface->format.colorspace != MDFN_COLORSPACE_RGB);
   }

   espec->DisplayRect.x = 0;
   espec->DisplayRect.y = 0;

   switch(VB3DMode)
   {
      default:
         espec->DisplayRect.w = 384;
         espec->DisplayRect.h = 224;
         break;

      case VB3DMODE_VLI:
         espec->DisplayRect.w = 768 * VBPrescale;
         espec->DisplayRect.h = 224;
         break;

      case VB3DMODE_HLI:
         espec->DisplayRect.w = 384;
         espec->DisplayRect.h = 448 * VBPrescale;
         break;

      case VB3DMODE_CSCOPE:
         espec->DisplayRect.w = 512;
         espec->DisplayRect.h = 384;
         break;

      case VB3DMODE_SIDEBYSIDE:
         espec->DisplayRect.w = 768 + VBSBS_Separation;
         espec->DisplayRect.h = 224;
         break;
   }

   surface = espec->surface;
   skip    = false;
   
   if(VidSettingsDirty)
   {
#if defined(WANT_32BPP)
	  memset(surface->pixels, 0, surface->pitchinpix * surface->h * 4);
#elif defined(WANT_16BPP)
	  memset(surface->pixels16, 0, surface->pitchinpix * surface->h * 2);
#endif

      VidSettingsDirty = false;
   }
}

void VIP_ResetTS(void)
{
   if(SBOUT_InactiveTime >= 0)
      SBOUT_InactiveTime -= last_ts;
   last_ts = 0;
}

#include "vip_draw.inc"

static INLINE void CopyFBColumnToTarget_Anaglyph_BASE(const bool DisplayActive_arg, const int lr)
{
   int y, y_sub;
   const int fb = DisplayFB;

   vb_pixel *target = VB_SURFACE_PIXELS(surface) + Column;
   const int32 pitchinpix = surface->pitchinpix;
   const uint8 *fb_source = &FB[fb][lr][64 * Column];

   if (DisplayActive_arg)
   {
      if (lr)
      {
         for(y = 56; y; y--)
         {
            uint32 source_bits = *fb_source;

            for(y_sub = 4; y_sub; y_sub--)
            {
               uint32 pixel  = BrightCLUT[lr][source_bits & 3];
               *target      |= pixel;

               source_bits >>= 2;
               target       += pitchinpix;
            }
            fb_source++;
         }
      }
      else
      {
         for(y = 56; y; y--)
         {
            uint32 source_bits = *fb_source;

            for(y_sub = 4; y_sub; y_sub--)
            {
               uint32 pixel  = BrightCLUT[lr][source_bits & 3];
               *target       = pixel;

               source_bits >>= 2;
               target       += pitchinpix;
            }
            fb_source++;
         }
      }
   }
   else if (!lr)
   {
      /* Display off: the left eye clears, ORing the right eye's 0 is a no-op. */
      for(y = 224; y; y--)
      {
         *target       = 0;
         target       += pitchinpix;
      }
   }
}

static void CopyFBColumnToTarget_Anaglyph(void)
{
   const int lr = (DisplayRegion & 2) >> 1;

   if(!lr)
      CopyFBColumnToTarget_Anaglyph_BASE(DisplayActive, 0);
   else
      CopyFBColumnToTarget_Anaglyph_BASE(DisplayActive, 1);
}

static uint8 AnaSlowBuf[384][224];

static INLINE void CopyFBColumnToTarget_AnaglyphSlow_BASE(const bool DisplayActive_arg, const int lr)
{
   const int fb = DisplayFB;
   const uint8 *fb_source = &FB[fb][lr][64 * Column];

   if(!lr)
   {
      uint8 *target = AnaSlowBuf[Column];

      if (DisplayActive_arg)
      {
         int y;
         for(y = 56; y; y--)
         {
            int y_sub;
            uint32 source_bits = *fb_source;

            for(y_sub = 4; y_sub; y_sub--)
            {
               uint32 pixel  = BrightnessCache[source_bits & 3];
               *target       = pixel;
               source_bits >>= 2;
               target++;
            }
            fb_source++;
         }
      }
      else
      {
         int y;
         for(y = 224; y; y--)
         {
            *target       = 0;
            target++;
         }
      }
   }
   else
   {
      int y;
      vb_pixel       *target = VB_SURFACE_PIXELS(surface) + Column;
      const uint8  *left_src = AnaSlowBuf[Column];
      const int32    pitchinpix = surface->pitchinpix;

      for(y = 56; y; y--)
      {
         int y_sub;
         uint32 source_bits = *fb_source;

         for(y_sub = 4; y_sub; y_sub--)
         {
            uint32 pixel  = AnaSlowColorLUT
               [*left_src]
               [DisplayActive_arg ? BrightnessCache[source_bits & 3] : 0];

            *target       = pixel;

            source_bits >>= 2;
            target       += pitchinpix;
            left_src++;
         }
         fb_source++;
      }
   }
}

static void CopyFBColumnToTarget_AnaglyphSlow(void)
{
   const int lr = (DisplayRegion & 2) >> 1;

   if(!lr)
      CopyFBColumnToTarget_AnaglyphSlow_BASE(DisplayActive, 0);
   else
      CopyFBColumnToTarget_AnaglyphSlow_BASE(DisplayActive, 1);
}

static void CopyFBColumnToTarget_CScope_BASE(const bool DisplayActive_arg, const int lr, const int dest_lr)
{
   int y, y_sub;
   const int fb = DisplayFB;
   const uint8 *fb_source = &FB[fb][lr][64 * Column];

   if(dest_lr)
   {
      vb_pixel *target = VB_SURFACE_PIXELS(surface) + (512 - 16 - 1) + (Column)
         * surface->pitchinpix;
      if(DisplayActive_arg)
      {
         for(y = 56; y; y--)
         {
            uint32 source_bits = *fb_source;

            for(y_sub = 4; y_sub; y_sub--)
            {
               *target       = BrightCLUT[lr][source_bits & 3];
               source_bits >>= 2;
               target--;
            }
            fb_source++;
         }
      }
      else
      {
         for(y = 224; y; y--)
         {
            *target       = 0;
            target--;
         }
      }
   }
   else
   {
      vb_pixel *target = VB_SURFACE_PIXELS(surface) + 16 + (383 - Column) * surface->pitchinpix;
      if(DisplayActive_arg)
      {
         for(y = 56; y; y--)
         {
            uint32 source_bits = *fb_source;

            for(y_sub = 4; y_sub; y_sub--)
            {
               *target       = BrightCLUT[lr][source_bits & 3];
               source_bits >>= 2;
               target++;
            }
            fb_source++;
         }
      }
      else
      {
         for(y = 224; y; y--)
         {
            *target       = 0;
            target++;
         }
      }
   }
}

static void CopyFBColumnToTarget_CScope(void)
{
   const int lr = (DisplayRegion & 2) >> 1;

   if(!lr)
      CopyFBColumnToTarget_CScope_BASE(DisplayActive, 0, 0 ^ VB3DReverse);
   else
      CopyFBColumnToTarget_CScope_BASE(DisplayActive, 1, 1 ^ VB3DReverse);
}

static void CopyFBColumnToTarget_SideBySide_BASE(const bool DisplayActive_arg, const int lr, const int dest_lr)
{
   const int fb = DisplayFB;
   vb_pixel *target = VB_SURFACE_PIXELS(surface) + Column + (dest_lr ? (384 + VBSBS_Separation) : 0);
   const int32 pitchinpix = surface->pitchinpix;
   const uint8 *fb_source = &FB[fb][lr][64 * Column];

   if(DisplayActive_arg)
   {
      int y;
      for(y = 56; y; y--)
      {
         int y_sub;
         uint32 source_bits = *fb_source;

         for(y_sub = 4; y_sub; y_sub--)
         {
            *target       = BrightCLUT[lr][source_bits & 3];
            source_bits >>= 2;
            target       += pitchinpix;
         }
         fb_source++;
      }
   }
   else
   {
      int y;
      for(y = 224; y; y--)
      {
         *target       = 0;
         target       += pitchinpix;
      }
   }
}

static void CopyFBColumnToTarget_SideBySide(void)
{
   const int lr = (DisplayRegion & 2) >> 1;

   if(!lr)
      CopyFBColumnToTarget_SideBySide_BASE(DisplayActive, 0, 0 ^ VB3DReverse);
   else
      CopyFBColumnToTarget_SideBySide_BASE(DisplayActive, 1, 1 ^ VB3DReverse);
}

static INLINE void CopyFBColumnToTarget_VLI_BASE(const bool DisplayActive_arg, const int lr, const int dest_lr)
{
   const int fb           = DisplayFB;
   vb_pixel *target       = VB_SURFACE_PIXELS(surface) + Column * 2 * VBPrescale + dest_lr;
   const int32 pitchinpix    = surface->pitchinpix;
   const uint8 *fb_source = &FB[fb][lr][64 * Column];

   if(DisplayActive_arg)
   {
      int y;
      for(y = 56; y; y--)
      {
         int y_sub;
         uint32 source_bits = *fb_source;

         for(y_sub = 4; y_sub; y_sub--)
         {
            uint32 ps;
            uint32 tv = BrightCLUT[0][source_bits & 3];
            for(ps = 0; ps < VBPrescale; ps++)
               target[ps * 2] = tv;

            source_bits >>= 2;
            target += pitchinpix;
         }
         fb_source++;
      }
   }
   else
   {
      int y;
      for(y = 224; y; y--)
      {
         uint32 ps;
         uint32 tv = 0;
         for(ps = 0; ps < VBPrescale; ps++)
            target[ps * 2] = tv;

         target       += pitchinpix;
      }
   }
}

static void CopyFBColumnToTarget_VLI(void)
{
   const int lr = (DisplayRegion & 2) >> 1;

   if(!lr)
      CopyFBColumnToTarget_VLI_BASE(DisplayActive, 0, 0 ^ VB3DReverse);
   else
      CopyFBColumnToTarget_VLI_BASE(DisplayActive, 1, 1 ^ VB3DReverse);
}

static INLINE void CopyFBColumnToTarget_HLI_BASE(const bool DisplayActive_arg, const int lr, const int dest_lr)
{
   const int fb = DisplayFB;
   const int32 pitchinpix = surface->pitchinpix;
   vb_pixel *target = VB_SURFACE_PIXELS(surface) + Column + dest_lr * pitchinpix;
   const uint8 *fb_source = &FB[fb][lr][64 * Column];

   if(VBPrescale <= 4)
   {
      int y;
      for(y = 56; y; y--)
      {
         int y_sub;
         uint32 source_bits = HLILUT[*fb_source];

         for(y_sub = 4 * VBPrescale; y_sub; y_sub--)
         {
            if(DisplayActive_arg)
               *target = BrightCLUT[0][source_bits & 3];
            else
               *target = 0;

            target += pitchinpix * 2;
            source_bits >>= 2;
         }
         fb_source++;
      }
   }
   else
   {
      int y;
      for(y = 56; y; y--)
      {
         int y_sub;
         uint32 source_bits = *fb_source;

         for(y_sub = 4; y_sub; y_sub--)
         {
            uint32 ps;
            for(ps = 0; ps < VBPrescale; ps++)
            {
               if(DisplayActive_arg)
                  *target = BrightCLUT[0][source_bits & 3];
               else
                  *target = 0;

               target += pitchinpix * 2;
            }

            source_bits >>= 2;
         }
         fb_source++;
      }
   }
}

static void CopyFBColumnToTarget_HLI(void)
{
   const int lr = (DisplayRegion & 2) >> 1;

   if (!lr)
      CopyFBColumnToTarget_HLI_BASE(DisplayActive, 0, 0 ^ VB3DReverse);
   else
      CopyFBColumnToTarget_HLI_BASE(DisplayActive, 1, 1 ^ VB3DReverse);
}

/* Instant display: both eyes of a frame converted at once, row by row, so the
 * surface is written in sequence instead of one column at a time. Each eye's
 * 4-column groups get the brightness the column table gives them, walked in
 * the order the per-column path used. */
static uint32 InstantCLUT[2][96][4];

static void CopyFBEyeInstant(int lr, vb_pixel *base, int32 row_step, uint32 rows_per_line,
      int32 col_step, uint32 cols_per_pixel)
{
   const uint8 *fb_source = FB[DisplayFB][lr];
   int32 yb, c;

   if(rows_per_line == 1 && cols_per_pixel == 1)
   {
      for(yb = 0; yb < 56; yb++)
      {
         vb_pixel *row = base + (yb * 4) * row_step;

         for(c = 0; c < 384; c++)
         {
            const uint32 *clut = InstantCLUT[lr][c >> 2];
            uint32 source_bits = fb_source[64 * c + yb];
            vb_pixel *t        = row + c * col_step;

            t[0]            = (vb_pixel)clut[source_bits & 3];
            t[row_step]     = (vb_pixel)clut[(source_bits >> 2) & 3];
            t[row_step * 2] = (vb_pixel)clut[(source_bits >> 4) & 3];
            t[row_step * 3] = (vb_pixel)clut[(source_bits >> 6) & 3];
         }
      }
      return;
   }

   for(yb = 0; yb < 56; yb++)
   {
      for(c = 0; c < 384; c++)
      {
         const uint32 *clut = InstantCLUT[lr][c >> 2];
         uint32 source_bits = fb_source[64 * c + yb];
         vb_pixel *t        = base + (yb * 4 * rows_per_line) * row_step + c * col_step;
         int k;

         for(k = 0; k < 4; k++)
         {
            vb_pixel v = (vb_pixel)clut[source_bits & 3];
            uint32 pr, pc;

            for(pr = 0; pr < rows_per_line; pr++)
            {
               for(pc = 0; pc < cols_per_pixel; pc++)
                  t[pc * 2] = v;
               t += row_step;
            }
            source_bits >>= 2;
         }
      }
   }
}

/* An eye whose brightness colours are all black adds nothing to anaglyph
 * output (the 2D presets draw one eye black). */
static bool InstantEyeUsed(int lr)
{
   int g;
   for(g = 0; g < 96; g++)
      if(InstantCLUT[lr][g][0] | InstantCLUT[lr][g][1] | InstantCLUT[lr][g][2] | InstantCLUT[lr][g][3])
         return true;
   return false;
}

#if defined(WANT_32BPP) && defined(__ARM_NEON) && !defined(__ARM_BIG_ENDIAN)
#include <arm_neon.h>
#define VIP_ANAGLYPH_NEON 1

/* One colour table per eye for the whole frame. */
static bool InstantEyeUniform(int lr)
{
   int g;
   for(g = 1; g < 96; g++)
      if(memcmp(InstantCLUT[lr][g], InstantCLUT[lr][0], sizeof(InstantCLUT[lr][0])))
         return false;
   return true;
}

/* 8 pixels per step: the 2-bit indices select each byte of the four colours
 * with vtbl, and vst4 interleaves the byte planes into 32-bit pixels. fb_b is
 * NULL when only one eye adds anything. */
static void CopyFBAnaglyphInstantNEON(uint32 *pixels, int32 pitch,
      const uint8 *fb_a, const uint32 *clut_a, const uint8 *fb_b, const uint32 *clut_b)
{
   uint8 src[2][384];
   uint8 tab[2][4][8];
   uint8x8_t ta[4], tb[4];
   int32 yb, x;
   int k, i, sub;

   for(k = 0; k < 4; k++)
   {
      for(i = 0; i < 8; i++)
      {
         tab[0][k][i] = i < 4 ? (uint8)(clut_a[i] >> (8 * k)) : 0;
         tab[1][k][i] = (i < 4 && fb_b) ? (uint8)(clut_b[i] >> (8 * k)) : 0;
      }
      ta[k] = vld1_u8(tab[0][k]);
      tb[k] = vld1_u8(tab[1][k]);
   }

   for(yb = 0; yb < 56; yb++)
   {
      for(x = 0; x < 384; x++)
         src[0][x] = fb_a[64 * x + yb];
      if(fb_b)
         for(x = 0; x < 384; x++)
            src[1][x] = fb_b[64 * x + yb];

      for(x = 0; x < 384; x += 8)
      {
         const uint8x8_t a = vld1_u8(&src[0][x]);
         const uint8x8_t b = vld1_u8(&src[1][x]);

         for(sub = 0; sub < 4; sub++)
         {
            const int8x8_t sh   = vdup_n_s8((int8)(-2 * sub));
            const uint8x8_t ia  = vand_u8(vshl_u8(a, sh), vdup_n_u8(3));
            uint8x8x4_t px;

            if(fb_b)
            {
               const uint8x8_t ib = vand_u8(vshl_u8(b, sh), vdup_n_u8(3));
               for(k = 0; k < 4; k++)
                  px.val[k] = vorr_u8(vtbl1_u8(ta[k], ia), vtbl1_u8(tb[k], ib));
            }
            else
               for(k = 0; k < 4; k++)
                  px.val[k] = vtbl1_u8(ta[k], ia);
            vst4_u8((uint8 *)(pixels + (yb * 4 + sub) * pitch + x), px);
         }
      }
   }
}
#endif

/* Anaglyph: both eyes combined in one pass, each pixel written once. */
static void CopyFBAnaglyphInstant(vb_pixel *pixels, int32 pitch)
{
   const uint8 *fb_l = FB[DisplayFB][0];
   const uint8 *fb_r = FB[DisplayFB][1];
   const bool use_l  = InstantEyeUsed(0);
   const bool use_r  = InstantEyeUsed(1);
   int32 yb, c;

   if(!use_l && !use_r)
   {
      for(yb = 0; yb < 224; yb++)
         memset(pixels + yb * pitch, 0, 384 * sizeof(vb_pixel));
      return;
   }

#ifdef VIP_ANAGLYPH_NEON
   if(InstantEyeUniform(0) && InstantEyeUniform(1))
   {
      if(use_l && use_r)
         CopyFBAnaglyphInstantNEON(pixels, pitch, fb_l, InstantCLUT[0][0], fb_r, InstantCLUT[1][0]);
      else if(use_l)
         CopyFBAnaglyphInstantNEON(pixels, pitch, fb_l, InstantCLUT[0][0], NULL, NULL);
      else
         CopyFBAnaglyphInstantNEON(pixels, pitch, fb_r, InstantCLUT[1][0], NULL, NULL);
      return;
   }
#endif

   if(!use_l || !use_r)
   {
      const int lr        = use_l ? 0 : 1;
      const uint8 *fb_src = FB[DisplayFB][lr];

      for(yb = 0; yb < 56; yb++)
      {
         vb_pixel *row = pixels + (yb * 4) * pitch;

         for(c = 0; c < 384; c++)
         {
            const uint32 *cl = InstantCLUT[lr][c >> 2];
            uint32 b         = fb_src[64 * c + yb];
            vb_pixel *t      = row + c;

            t[0]         = (vb_pixel)cl[b & 3];
            t[pitch]     = (vb_pixel)cl[(b >> 2) & 3];
            t[pitch * 2] = (vb_pixel)cl[(b >> 4) & 3];
            t[pitch * 3] = (vb_pixel)cl[(b >> 6) & 3];
         }
      }
      return;
   }

   for(yb = 0; yb < 56; yb++)
   {
      vb_pixel *row = pixels + (yb * 4) * pitch;

      for(c = 0; c < 384; c++)
      {
         const uint32 *cl = InstantCLUT[0][c >> 2];
         const uint32 *cr = InstantCLUT[1][c >> 2];
         uint32 bl        = fb_l[64 * c + yb];
         uint32 br        = fb_r[64 * c + yb];
         vb_pixel *t      = row + c;
         int k;

         for(k = 0; k < 4; k++)
         {
            *t  = (vb_pixel)(cl[bl & 3] | cr[br & 3]);
            bl >>= 2;
            br >>= 2;
            t   += pitch;
         }
      }
   }
}

static void CopyFBAnaglyphSlowInstant(vb_pixel *pixels, int32 pitch)
{
   const uint8 *fb_l = FB[DisplayFB][0];
   const uint8 *fb_r = FB[DisplayFB][1];
   int32 yb, c;

   for(yb = 0; yb < 56; yb++)
   {
      vb_pixel *row = pixels + (yb * 4) * pitch;

      for(c = 0; c < 384; c++)
      {
         const uint32 *cl = InstantCLUT[0][c >> 2];
         const uint32 *cr = InstantCLUT[1][c >> 2];
         uint32 bl        = fb_l[64 * c + yb];
         uint32 br        = fb_r[64 * c + yb];
         vb_pixel *t      = row + c;
         int k;

         for(k = 0; k < 4; k++)
         {
            *t  = (vb_pixel)AnaSlowColorLUT[cl[bl & 3]][cr[br & 3]];
            bl >>= 2;
            br >>= 2;
            t   += pitch;
         }
      }
   }
}

static void CopyFBToTargetInstant(void)
{
   const int32 pitch = surface->pitchinpix;
   vb_pixel *pixels  = VB_SURFACE_PIXELS(surface);
   uint8 save_Repeat = Repeat;
   int lr, g;

   if(VB3DMode == VB3DMODE_CSCOPE)
   {
      /* CScope already writes each column contiguously. */
      int32 save_DisplayRegion = DisplayRegion;
      int32 save_Column        = Column;

      for(lr = 0; lr < 2; lr++)
      {
         DisplayRegion = lr << 1;
         for(Column = 0; Column < 384; Column++)
         {
            if(!(Column & 3))
            {
               uint16 ctdata = VIP_MA16R16(DRAM, 0x1DFFE - ((Column >> 2) * 2) - (lr ? 0 : 0x200));

               if((ctdata >> 8) != Repeat)
               {
                  Repeat = ctdata >> 8;
                  RecalcBrightnessCache();
               }
            }
            CopyFBColumnToTarget();
         }
      }
      DisplayRegion = save_DisplayRegion;
      Column        = save_Column;
      Repeat        = save_Repeat;
      RecalcBrightnessCache();
      return;
   }

   /* Display off writes 0 where the image would go (slow anaglyph: the
    * colour of two black eyes). */
   if(!DisplayActive)
      memset(InstantCLUT, 0, sizeof(InstantCLUT));
   else
   {
      for(lr = 0; lr < 2; lr++)
      {
         for(g = 0; g < 96; g++)
         {
            uint16 ctdata = VIP_MA16R16(DRAM, 0x1DFFE - (g * 2) - (lr ? 0 : 0x200));
            int i;

            if((ctdata >> 8) != Repeat)
            {
               Repeat = ctdata >> 8;
               RecalcBrightnessCache();
            }

            for(i = 0; i < 4; i++)
            {
               switch(VB3DMode)
               {
                  case VB3DMODE_VLI:
                  case VB3DMODE_HLI:
                     InstantCLUT[lr][g][i] = BrightCLUT[0][i];
                     break;
                  default:
                     if(CopyFBColumnToTarget == CopyFBColumnToTarget_AnaglyphSlow)
                        InstantCLUT[lr][g][i] = BrightnessCache[i];
                     else
                        InstantCLUT[lr][g][i] = BrightCLUT[lr][i];
                     break;
               }
            }
         }
      }
      Repeat = save_Repeat;
      RecalcBrightnessCache();
   }

   switch(VB3DMode)
   {
      case VB3DMODE_SIDEBYSIDE:
         for(lr = 0; lr < 2; lr++)
            CopyFBEyeInstant(lr, pixels + (((lr ^ VB3DReverse) & 1) ? (384 + VBSBS_Separation) : 0),
                  pitch, 1, 1, 1);
         break;

      case VB3DMODE_VLI:
         for(lr = 0; lr < 2; lr++)
            CopyFBEyeInstant(lr, pixels + ((lr ^ VB3DReverse) & 1), pitch, 1, 2 * VBPrescale, VBPrescale);
         break;

      case VB3DMODE_HLI:
         for(lr = 0; lr < 2; lr++)
            CopyFBEyeInstant(lr, pixels + ((lr ^ VB3DReverse) & 1) * pitch, pitch * 2, VBPrescale, 1, 1);
         break;

      default:
         if(CopyFBColumnToTarget == CopyFBColumnToTarget_AnaglyphSlow)
            CopyFBAnaglyphSlowInstant(pixels, pitch);
         else
            CopyFBAnaglyphInstant(pixels, pitch);
         break;
   }
}

v810_timestamp_t MDFN_FASTCALL VIP_Update(const v810_timestamp_t timestamp)
{
   int32 clocks = timestamp - last_ts;
   int32 running_timestamp = timestamp;

   while(clocks > 0)
   {
      int32 chunk_clocks = clocks;

      if(DrawingCounter > 0 && chunk_clocks > DrawingCounter)
         chunk_clocks = DrawingCounter;
      if(chunk_clocks > ColumnCounter)
         chunk_clocks = ColumnCounter;

      running_timestamp += chunk_clocks;

      if(DrawingCounter > 0)
      {
         DrawingCounter -= chunk_clocks;
         if(DrawingCounter <= 0)
         {
            MDFN_ALIGN(8) uint8 DrawingBuffers[2][512 * 8];	/* Don't decrease this from 512 unless you adjust vip_draw.inc(including areas that draw off-visible >= 384 and >= -7 for speed reasons) */

            if(skip && InstantDisplayHack && AllowDrawSkip) { }
            else
            {
               int lr;
               VIP_DrawBlock(DrawingBlock, DrawingBuffers[0] + 8, DrawingBuffers[1] + 8);

               for(lr = 0; lr < 2; lr++)
               {
                  int x;
                  uint8 *FB_Target = FB[DrawingFB][lr] + DrawingBlock * 2;

                  for(x = 0; x < 384; x++)
                  {
                     FB_Target[64 * x + 0] = (DrawingBuffers[lr][8 + x + 512 * 0] << 0)
                        | (DrawingBuffers[lr][8 + x + 512 * 1] << 2)
                        | (DrawingBuffers[lr][8 + x + 512 * 2] << 4)
                        | (DrawingBuffers[lr][8 + x + 512 * 3] << 6);

                     FB_Target[64 * x + 1] = (DrawingBuffers[lr][8 + x + 512 * 4] << 0) 
                        | (DrawingBuffers[lr][8 + x + 512 * 5] << 2)
                        | (DrawingBuffers[lr][8 + x + 512 * 6] << 4) 
                        | (DrawingBuffers[lr][8 + x + 512 * 7] << 6);

                  }
               }
            }

            SBOUT_InactiveTime = running_timestamp + 1120;
            SB_Latch = DrawingBlock;	/* Not exactly correct, but probably doesn't matter. */

            DrawingBlock++;
            if(DrawingBlock == 28)
            {
               DrawingActive = false;

               InterruptPending |= INT_XP_END;
               CheckIRQ();
            }
            else
               DrawingCounter += 1120 * 4;
         }
      }

      ColumnCounter -= chunk_clocks;
      if(ColumnCounter == 0)
      {
         if(DisplayRegion & 1)
         {
            if(!(Column & 3))
            {
               const int lr = (DisplayRegion & 2) >> 1;
               uint16 ctdata = VIP_MA16R16(DRAM, 0x1DFFE - ((Column >> 2) * 2) - (lr ? 0 : 0x200));

               if((ctdata >> 8) != Repeat)
               {
                  Repeat = ctdata >> 8;
                  RecalcBrightnessCache();
               }
            }
            if(!skip && !InstantDisplayHack)
               CopyFBColumnToTarget();
         }

         ColumnCounter = 259;
         Column++;
         if(Column == 384)
         {
            Column = 0;

            if(DisplayActive)
            {
               if(DisplayRegion & 1)	/* Did we just finish displaying an active region? */
               {
                  if(DisplayRegion & 2)	/* finished displaying right eye */
                     InterruptPending |= INT_RFB_END;
                  else		/* Otherwise, left eye */
                     InterruptPending |= INT_LFB_END;

                  CheckIRQ();
               }
            }

            DisplayRegion = (DisplayRegion + 1) & 3;

            if(DisplayRegion == 0)	/* New frame start */
            {
               DisplayActive = DPCTRL & 0x2;

               if(DisplayActive)
               {
                  InterruptPending |= INT_FRAME_START;
                  CheckIRQ();
               }
               GameFrameCounter++;
               if(GameFrameCounter > FRMCYC) /* New game frame start? */
               {
                  InterruptPending |= INT_GAME_START;
                  CheckIRQ();

                  if(XPCTRL & XPCTRL_XP_EN)
                  {
                     DisplayFB      = DrawingFB;
                     DrawingFB     ^= 1;
                     DrawingBlock   = 0;
                     DrawingActive  = true;
                     DrawingCounter = 1120 * 4;
                  }

                  GameFrameCounter = 0;
               }

               if(!skip && InstantDisplayHack)
                  CopyFBToTargetInstant();

               VB_ExitLoop();
            }
         }
      }

      clocks -= chunk_clocks;
   }

   last_ts = timestamp;

   return (timestamp + ColumnCounter);
}

int VIP_StateAction(StateMem *sm, int load, int data_only)
{
   SFORMAT StateRegs[] =
   {
      SFARRAY(FB[0][0], 0x6000 * 2 * 2),
      SFARRAY16(CHR_RAM, 0x8000 / sizeof(uint16)),
      SFARRAY16(DRAM, 0x20000 / sizeof(uint16)),

      SFVAR(InterruptPending),
      SFVAR(InterruptEnable),

      SFVAR(BRTA),
      SFVAR(BRTB), 
      SFVAR(BRTC),
      SFVAR(REST),

      SFVAR(FRMCYC),
      SFVAR(DPCTRL),

      SFVARN_BOOL(DisplayActive, "DisplayActive"),

      SFVAR(XPCTRL),
      SFVAR(SBCMP),
      SFARRAY16(SPT, 4),
      SFARRAY16(GPLT, 4),	/* FIXME */
      SFARRAY16(JPLT, 4),

      SFVAR(BKCOL),

      SFVAR(Column),
      SFVAR(ColumnCounter),

      SFVAR(DisplayRegion),
      SFVARN_BOOL(DisplayFB, "DisplayFB"),

      SFVAR(GameFrameCounter),

      SFVAR(DrawingCounter),

      SFVARN_BOOL(DrawingActive, "DrawingActive"),
      SFVARN_BOOL(DrawingFB, "DrawingFB"),
      SFVAR(DrawingBlock),

      SFVAR(SB_Latch),
      SFVAR(SBOUT_InactiveTime),

      SFVAR(Repeat),
      SFEND
   };

   int ret = MDFNSS_StateAction(sm, load, data_only, StateRegs, "VIP", false);

   if(load)
   {
      int i;

      Column %= 384;
      if(Column < 0)
         Column += 384;

      if(ColumnCounter < 1)
         ColumnCounter = 1;
      else if(ColumnCounter > 1000)
         ColumnCounter = 1000;

      /* DrawingBlock indexes the framebuffer via FB[..] + DrawingBlock * 2
       * and only ever holds 0..27 in normal operation (it is reset when it
       * reaches 28). An out-of-range value from a savestate would move the
       * 384-pixel column store past the end of FB. SB_Latch shadows it and
       * is left-shifted by 8 when read back, so clamp it the same way. */
      if(DrawingBlock >= 28)
         DrawingBlock = 0;

      if(SB_Latch < 0 || SB_Latch >= 28)
         SB_Latch = 0;

      RecalcBrightnessCache();
      for(i = 0; i < 4; i++)
      {
         Recalc_GPLT_Cache(i);
         Recalc_JPLT_Cache(i);
      }
   }

   return(ret);
}

uint32 VIP_GetRegister(const unsigned int id, char *special, const uint32 special_len)
{
   switch(id)
   {
      case VIP_GSREG_IPENDING:
         return InterruptPending;
      case VIP_GSREG_IENABLE:
         return InterruptEnable;
      case VIP_GSREG_DPCTRL:
         return DPCTRL;
      case VIP_GSREG_BRTA:
         return BRTA;
      case VIP_GSREG_BRTB:
         return BRTB;
      case VIP_GSREG_BRTC:
         return BRTC;
      case VIP_GSREG_REST:
         return REST;
      case VIP_GSREG_FRMCYC:
         return FRMCYC;
      case VIP_GSREG_XPCTRL:
         return XPCTRL | (SBCMP << 8);
      case VIP_GSREG_SPT0:
      case VIP_GSREG_SPT1:
      case VIP_GSREG_SPT2:
      case VIP_GSREG_SPT3:
         return SPT[id - VIP_GSREG_SPT0];
      case VIP_GSREG_GPLT0:
      case VIP_GSREG_GPLT1:
      case VIP_GSREG_GPLT2:
      case VIP_GSREG_GPLT3:
         return GPLT[id - VIP_GSREG_GPLT0];
      case VIP_GSREG_JPLT0:
      case VIP_GSREG_JPLT1:
      case VIP_GSREG_JPLT2:
      case VIP_GSREG_JPLT3:
         return JPLT[id - VIP_GSREG_JPLT0];
      case VIP_GSREG_BKCOL:
         return BKCOL;
   }

   return 0xDEADBEEF;
}

void VIP_SetRegister(const unsigned int id, const uint32 value)
{
   switch(id)
   {
      case VIP_GSREG_IPENDING:
         InterruptPending = value & 0xE01F;
         CheckIRQ();
         break;

      case VIP_GSREG_IENABLE:
         InterruptEnable = value & 0xE01F;
         CheckIRQ();
         break;

      case VIP_GSREG_DPCTRL:
         DPCTRL = value & 0x703;	/* FIXME(Lower bit?) */
         break;

      case VIP_GSREG_BRTA:
         BRTA = value & 0xFF;
         RecalcBrightnessCache();
         break;

      case VIP_GSREG_BRTB:
         BRTB = value & 0xFF;
         RecalcBrightnessCache();
         break;

      case VIP_GSREG_BRTC:
         BRTC = value & 0xFF;
         RecalcBrightnessCache();
         break;

      case VIP_GSREG_REST:
         REST = value & 0xFF;
         RecalcBrightnessCache();
         break;

      case VIP_GSREG_FRMCYC:
         FRMCYC = value & 0xF;
         break;

      case VIP_GSREG_XPCTRL:
         XPCTRL = value & 0x2;
         SBCMP = (value >> 8) & 0x1f;
         break;

      case VIP_GSREG_SPT0:
      case VIP_GSREG_SPT1:
      case VIP_GSREG_SPT2:
      case VIP_GSREG_SPT3:
         SPT[id - VIP_GSREG_SPT0] = value & 0x3FF;
         break;

      case VIP_GSREG_GPLT0:
      case VIP_GSREG_GPLT1:
      case VIP_GSREG_GPLT2:
      case VIP_GSREG_GPLT3:
         GPLT[id - VIP_GSREG_GPLT0] = value & 0xFC;
         Recalc_GPLT_Cache(id - VIP_GSREG_GPLT0);
         break;

      case VIP_GSREG_JPLT0:
      case VIP_GSREG_JPLT1:
      case VIP_GSREG_JPLT2:
      case VIP_GSREG_JPLT3:
         JPLT[id - VIP_GSREG_JPLT0] = value & 0xFC;
         Recalc_JPLT_Cache(id - VIP_GSREG_JPLT0);
         break;

      case VIP_GSREG_BKCOL:
         BKCOL = value & 0x03;
         break;
   }
}
