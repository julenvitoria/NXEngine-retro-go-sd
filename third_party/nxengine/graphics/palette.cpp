
#include "../nx.h"
#include "palette.h"
#include "palette.fdh"
#ifdef NXENGINE_GW
#include "gw_malloc.h"
#include "gw_mem.h"
#include <string.h>
#endif

#define MAX_COLORS		256
static SDL_Color screenpal[MAX_COLORS];
int ncolors = -1;

#ifdef NX_MEMLOG
/* Test builds (make MEMLOG=1): what each image got of the screen's 240 colours, for the
 * memory report. A colour that found no free slot is given the nearest one there is. */
const char *gw_pal_name;
#define PAL_EV_N 48
static struct {
	char name[20];
	short stage, used, before, after, nearest;
	int worst;                      /* largest squared distance of a nearest match */
	uint8_t want[3], got[3];        /* that colour, and the one it was given */
} s_pal_ev[PAL_EV_N];
static int s_pal_evs;
static int s_pal_nearest, s_pal_worst;
static uint8_t s_pal_want[3], s_pal_got[3];

extern "C" void gw_pal_dump(FILE *f)
{
	fprintf(f, "\npalette (stage: image, colours it uses, screen colours before -> after, "
	           "given the nearest instead: n, worst case wanted -> got):\n");
	int first = s_pal_evs > PAL_EV_N ? s_pal_evs - PAL_EV_N : 0;
	for (int e = first; e < s_pal_evs; e++)
	{
		int i = e % PAL_EV_N;
		fprintf(f, "  %d: %s, %d, %d -> %d", s_pal_ev[i].stage, s_pal_ev[i].name, s_pal_ev[i].used,
		        s_pal_ev[i].before, s_pal_ev[i].after);
		if (s_pal_ev[i].nearest)
			fprintf(f, ", nearest %d, %02x%02x%02x -> %02x%02x%02x", s_pal_ev[i].nearest,
			        s_pal_ev[i].want[0], s_pal_ev[i].want[1], s_pal_ev[i].want[2],
			        s_pal_ev[i].got[0], s_pal_ev[i].got[1], s_pal_ev[i].got[2]);
		fprintf(f, "\n");
	}
}
#endif

// clear out all palette entries
void palette_reset(void)
{
	ncolors = 0;
#ifdef NXENGINE_GW
	memset(screenpal, 0, sizeof(screenpal));
#endif
}

// given a paletted surface add it's colors in to the screen colormap
// then return a surface with the color indexes remapped ready to
// be displayed on the screen. insfc is either freed, or reused to
// create the returned surface.
SDL_Surface *palette_add(SDL_Surface *sfc)
{
SDL_Palette *pal = sfc->format->palette;
int remap[MAX_COLORS];
int i;

	if (sfc->format->BitsPerPixel > 8)
	{
		staterr("palette_add: input surface is > 8bpp");
		return NULL;
	}
	
#ifdef NXENGINE_GW
	/* BMP palettes are often 256 slots with ~16 real colors; registering
	 * unused slots fills the CLUT with junk → nearest-match garbage and
	 * wrong collision-looking scenery after TRA. Only map used indices. */
	uint8_t used[MAX_COLORS];
	memset(used, 0, sizeof(used));
	used[0] = 1; /* black / colorkey */
	if (sfc->pixels && sfc->w > 0 && sfc->h > 0) {
		const int bottomup = (sfc->flags & 0x10000000u) != 0; /* SDL_GW_BOTTOMUP */
		for (int y = 0; y < sfc->h; y++) {
			int sy = bottomup ? (sfc->h - 1 - y) : y;
			const uint8_t *row =
				(const uint8_t *)sfc->pixels + (size_t)sy * (size_t)sfc->pitch;
			for (int x = 0; x < sfc->w; x++)
				used[row[x]] = 1;
		}
	} else {
		/* No pixels yet — fall back to full palette (should be rare). */
		for (i = 0; i < pal->ncolors && i < MAX_COLORS; i++)
			used[i] = 1;
	}

	int n_used = 0;
	for (i = 0; i < MAX_COLORS; i++)
		if (used[i]) n_used++;
#ifdef NX_MEMLOG
	int pal_before = ncolors;
	s_pal_nearest = 0;
	s_pal_worst = -1;
#endif
	stat("palette_add: %d used colors (pal slots %d), screen has %d",
	     n_used, pal->ncolors, ncolors);

	for (i = 0; i < MAX_COLORS; i++) {
		if (!used[i] || i >= pal->ncolors) {
			remap[i] = 0;
			continue;
		}
		remap[i] = palette_alloc(pal->colors[i].r, pal->colors[i].g, pal->colors[i].b);
		if (remap[i] == -1)
			remap[i] = 0;
	}
#else
	stat("palette_add: adding %d colors to screen palette...", pal->ncolors);
	for(i=0;i<pal->ncolors;i++)
	{
		remap[i] = palette_alloc(pal->colors[i].r, pal->colors[i].g, pal->colors[i].b);
		if (remap[i] == -1)
			return sfc;
	}
#endif
	
	SDL_SetColors(screen->GetSDLSurface(), screenpal, 0, ncolors);

#ifdef NX_MEMLOG
	{
		int i2 = s_pal_evs++ % PAL_EV_N;
		memset(&s_pal_ev[i2], 0, sizeof(s_pal_ev[i2]));
		strncpy(s_pal_ev[i2].name, gw_pal_name ? gw_pal_name : "?", sizeof(s_pal_ev[i2].name) - 1);
		gw_pal_name = NULL;
		s_pal_ev[i2].stage = (short)game.curmap;
		s_pal_ev[i2].used = (short)n_used;
		s_pal_ev[i2].before = (short)pal_before;
		s_pal_ev[i2].after = (short)ncolors;
		s_pal_ev[i2].nearest = (short)s_pal_nearest;
		s_pal_ev[i2].worst = s_pal_worst;
		memcpy(s_pal_ev[i2].want, s_pal_want, 3);
		memcpy(s_pal_ev[i2].got, s_pal_got, 3);
	}
#endif

#ifdef NXENGINE_GW
	/* Sheets stay XIP in flash — attach a 256-byte index remap for blit,
	 * do not rewrite pixel bytes. Remap lives on AHB with the sheet wrapper
	 * and is freed by FlushSheets / SDL_FreeSurface. */
	{
		Uint8 *table = sfc->gw_index_remap;
		if (!table) {
			table = (Uint8 *)gw_calloc_ahb(256, 1);
			sfc->gw_index_remap = table;
		}
		if (table) {
			for (i = 0; i < MAX_COLORS; i++)
				table[i] = (Uint8)remap[i];
			/*
			 * Cave Story .pbm colorkey is always source index 0 (black).
			 * Do NOT remap format->colorkey through the table repeatedly —
			 * after the first palette_add it already holds a screen index,
			 * and table[screen_idx] corrupts transparency (wrong colors +
			 * more opaque pixels → slower blits).
			 */
			if (sfc->flags & SDL_SRCCOLORKEY)
				sfc->format->colorkey = table[0];
		}
	}
#else
	(void)remap;
#endif
	return sfc;
}


// add the given color to the screen palette and return it's index.
int palette_alloc(uint8_t r, uint8_t g, uint8_t b)
{
int i;

	for(i=0;i<ncolors;i++)
	{
		if (screenpal[i].r == r && \
			screenpal[i].g == g && \
			screenpal[i].b == b)
		{
			return i;
		}
	}
	
#ifdef NXENGINE_GW
	/* Slots 240..255 reserved for font glyphs (SDL_GW_AllocColor). */
	const int limit = 240;
#else
	const int limit = MAX_COLORS;
#endif
	if (ncolors >= limit)
	{
#ifdef NXENGINE_GW
		int best = 0, bestd = 1 << 30;
		for (i = 0; i < ncolors; i++) {
			int dr = (int)screenpal[i].r - r;
			int dg = (int)screenpal[i].g - g;
			int db = (int)screenpal[i].b - b;
			int d = dr * dr + dg * dg + db * db;
			if (d < bestd) {
				bestd = d;
				best = i;
			}
		}
#ifdef NX_MEMLOG
		s_pal_nearest++;
		if (bestd > s_pal_worst) {
			s_pal_worst = bestd;
			s_pal_want[0] = r; s_pal_want[1] = g; s_pal_want[2] = b;
			s_pal_got[0] = screenpal[best].r; s_pal_got[1] = screenpal[best].g; s_pal_got[2] = screenpal[best].b;
		}
#endif
		return best;
#else
		staterr("palette_alloc: out of color space!");
		return -1;
#endif
	}
	
	screenpal[ncolors].r = r;
	screenpal[ncolors].g = g;
	screenpal[ncolors].b = b;
	return ncolors++;
}
