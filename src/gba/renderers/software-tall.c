/* Copyright (c) 2013-2026 Jeffrey Pfau and contributors
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include "gba/renderers/software-private.h"

#include <mgba/internal/arm/macros.h>
#include <mgba/internal/gba/memory.h>

/* 240x180 output for games built on Pokemon Ruby, Sapphire, FireRed, LeafGreen and Emerald
 *
 * The overworld engine of these games keeps a 256x256 ring buffer of map on BG1-3. It redraws at
 * least 15 rows of 16 lines, from 40 lines above the screen to 200 lines below its top, less up to
 * 16 lines while walking, and only hides map objects once they are 16 lines off screen. So the 10
 * lines on either side of the screen already hold the right map and sprites. The GBA just has no
 * scanlines to show them on.
 *
 * Everything else these games draw (battles, menus) is a fixed layout of 160 lines and may have
 * garbage off screen. There the edge of the picture is extended instead.
 */
// Where FireRed v1.0 keeps its main loop, and what is there while in the overworld
#define IWRAM_CALLBACK1 0x30F0
#define IWRAM_CALLBACK2 0x30F4
#define CB1_OVERWORLD 0x08056535
#define CB2_OVERWORLD_BASIC 0x080565A9
#define CB2_OVERWORLD 0x080565B5

// How many lines at either end of the screen take part in drawing the margins
#define EDGE_LINES 3

#define ROM_GAME_CODE 0xAC
#define ROM_REVISION 0xBC
#define ROM_HEADER_END 0xC0

// Hacks built from the decompilation have the same header as FireRed v1.0, but their code is elsewhere.
// Binary hacks may hook some of these functions, so finding any one of them in its place is enough.
static bool _hasFireRedCode(const uint8_t* rom, size_t romSize) {
	static const struct {
		uint32_t address;
		uint8_t code[12];
	} functions[] = {
		{ CB1_OVERWORLD, { 0x10, 0xB5, 0x09, 0x4C, 0x61, 0x68, 0x09, 0x48, 0x81, 0x42, 0x17, 0xD1 } },
		{ CB2_OVERWORLD_BASIC, { 0x00, 0xB5, 0xFF, 0xF7, 0xE5, 0xFF, 0x01, 0xBC, 0x00, 0x47, 0x00, 0x00 } },
		{ CB2_OVERWORLD, { 0x10, 0xB5, 0x09, 0x48, 0xC0, 0x79, 0xC0, 0x09, 0x04, 0x1C, 0x00, 0x2C } },
	};
	size_t i;
	for (i = 0; i < sizeof(functions) / sizeof(*functions); ++i) {
		// Without the Thumb bit
		size_t offset = (functions[i].address & ~1) - GBA_BASE_ROM0;
		if (romSize >= offset + sizeof(functions[i].code) && memcmp(&rom[offset], functions[i].code, sizeof(functions[i].code)) == 0) {
			return true;
		}
	}
	return false;
}

enum GBAVideoTallGame GBAVideoTallIdentify(const void* rom, size_t romSize) {
	const uint8_t* bytes = rom;
	if (!bytes || romSize < ROM_HEADER_END) {
		return GBA_VIDEO_TALL_GAME_OTHER;
	}
	// Hacks keep the game code of the game they are based on
	const uint8_t* code = &bytes[ROM_GAME_CODE];
	if (memcmp(code, "BPRE", 4) == 0 && bytes[ROM_REVISION] == 0 && _hasFireRedCode(bytes, romSize)) {
		return GBA_VIDEO_TALL_GAME_FIRERED;
	}
	// Ruby, Sapphire, FireRed, LeafGreen, Emerald
	static const char codes[][4] = { "AXV", "AXP", "BPR", "BPG", "BPE" };
	size_t i;
	for (i = 0; i < sizeof(codes) / sizeof(*codes); ++i) {
		if (memcmp(code, codes[i], 3) == 0) {
			return GBA_VIDEO_TALL_GAME_COMPATIBLE;
		}
	}
	return GBA_VIDEO_TALL_GAME_OTHER;
}

// The layer setup of the overworld. The unusual order of the maps doesn't occur on other screens.
static bool _hasFieldLayout(const struct GBAVideoSoftwareRenderer* renderer) {
	static const uint32_t screenBase[4] = { 31 << 11, 29 << 11, 28 << 11, 30 << 11 };
	int i;
	for (i = 0; i < 4; ++i) {
		const struct GBAVideoSoftwareBackground* bg = &renderer->bg[i];
		if (bg->screenBase != screenBase[i] || bg->size != 0 || bg->multipalette || bg->charBase != (i ? 0 : 2 << 14)) {
			return false;
		}
	}
	return true;
}

static bool _isField(const struct GBAVideoSoftwareRenderer* renderer) {
	if (GBARegisterDISPCNTGetMode(renderer->dispcnt) != 0) {
		return false;
	}
	if (renderer->tallIwram) {
		// FireRed v1.0 and binary hacks of it have their main loop in a known place
		uint32_t callback;
		LOAD_32(callback, IWRAM_CALLBACK2, renderer->tallIwram);
		if (callback == CB2_OVERWORLD || callback == CB2_OVERWORLD_BASIC) {
			return renderer->bg[1].size == 0 && renderer->bg[2].size == 0 && renderer->bg[3].size == 0;
		}
		LOAD_32(callback, IWRAM_CALLBACK1, renderer->tallIwram);
		if (callback != CB1_OVERWORLD) {
			return false;
		}
	}
	// Anything else, such as games built from the decompilations, has it anywhere
	if (!_hasFieldLayout(renderer)) {
		return false;
	}
	// The map layers scroll together, except in the effects that lead from the overworld to a battle
	return renderer->tallInField || (renderer->bg[1].y == renderer->bg[2].y && renderer->bg[1].y == renderer->bg[3].y &&
	       renderer->bg[1].x == renderer->bg[2].x && renderer->bg[1].x == renderer->bg[3].x);
}

void GBAVideoSoftwareRendererTallUpdateMode(struct GBAVideoSoftwareRenderer* renderer) {
	bool inField = _isField(renderer);
	if (inField != renderer->tallInField) {
		renderer->tallInField = inField;
		// The margins are drawn along with these
		int i;
		for (i = 0; i < EDGE_LINES; ++i) {
			int bottom = GBA_VIDEO_VERTICAL_PIXELS - 1 - i;
			DIRTY_SCANLINE(renderer, i);
			DIRTY_SCANLINE(renderer, bottom);
		}
	}
}

static uint16_t _mapEntry(const struct GBAVideoSoftwareRenderer* renderer, const struct GBAVideoSoftwareBackground* bg, int inX, int inY) {
	uint32_t address = bg->screenBase + ((inY & 0xF8) << 3) + ((inX & 0xF8) >> 2);
	if (bg->size & 1) {
		address += (inX & 0x100) << 3;
	}
	if (bg->size == 2) {
		address += (inY & 0x100) << 3;
	} else if (bg->size == 3) {
		address += (inY & 0x100) << 4;
	}
	uint16_t mapData;
	LOAD_16(mapData, address & 0xFFFE, renderer->d.vram);
	return mapData;
}

static uint32_t _tileRow(const struct GBAVideoSoftwareRenderer* renderer, const struct GBAVideoSoftwareBackground* bg, uint16_t mapData, int row) {
	uint32_t address = bg->charBase + (GBA_TEXT_MAP_TILE(mapData) << 5) + (row << 2);
	if (address >= 0x10000) {
		return 0;
	}
	uint32_t tileData;
	LOAD_32(tileData, address, renderer->d.vram);
	return tileData;
}

static bool _rowIsOpaque(uint32_t tileData) {
	return !((tileData - 0x11111111) & ~tileData & 0x88888888);
}

static bool _tileIsEmpty(const struct GBAVideoSoftwareRenderer* renderer, const struct GBAVideoSoftwareBackground* bg, uint16_t mapData) {
	int i;
	for (i = 0; i < 8; ++i) {
		if (_tileRow(renderer, bg, mapData, i)) {
			return false;
		}
	}
	return true;
}

enum {
	TALL_ROWS = GBA_VIDEO_VERTICAL_PIXELS / 8,
	TALL_MARGIN_ROWS = (GBA_VIDEO_TALL_MARGIN + 7) / 8,
};

struct TallCarry {
	bool any;
	bool active[64];
	uint16_t entries[TALL_MARGIN_ROWS][64];
};

/* Continues a column of tiles covering the full height, by finding out how often its pattern
 * repeats. Other things may lie on top of it, so the most common tile at each point counts. */
enum TallColumn {
	TALL_COLUMN_PARTIAL,
	TALL_COLUMN_IRREGULAR,
	TALL_COLUMN_CONTINUED,
};

static enum TallColumn _continueColumn(const struct GBAVideoSoftwareRenderer* renderer, const struct GBAVideoSoftwareBackground* bg, int edgeY, int inX, struct TallCarry* carry) {
	uint16_t column[TALL_ROWS];
	int i;
	if (bg->y & 7) {
		return TALL_COLUMN_PARTIAL;
	}
	for (i = 0; i < TALL_ROWS; ++i) {
		column[i] = _mapEntry(renderer, bg, inX, bg->y + i * 8);
		if (!GBA_TEXT_MAP_TILE(column[i])) {
			return TALL_COLUMN_PARTIAL;
		}
	}
	int period;
	for (period = 1; period <= 4; ++period) {
		uint16_t common[4];
		int covered = 0;
		int phase;
		for (phase = 0; phase < period; ++phase) {
			int best = 0;
			for (i = phase; i < TALL_ROWS; i += period) {
				int count = 0;
				int j;
				for (j = phase; j < TALL_ROWS; j += period) {
					count += column[i] == column[j];
				}
				if (count > best) {
					best = count;
					common[phase] = column[i];
				}
			}
			covered += best;
		}
		// Shorter periods are less likely to be a coincidence
		if (covered * 100 >= TALL_ROWS * (period == 1 ? 40 : 60)) {
			for (i = 0; i < TALL_MARGIN_ROWS; ++i) {
				int row = edgeY ? TALL_ROWS + i : i - TALL_MARGIN_ROWS + period * TALL_MARGIN_ROWS;
				carry->entries[i][(inX >> 3) & 0x3F] = common[row % period];
			}
			return TALL_COLUMN_CONTINUED;
		}
	}
	return TALL_COLUMN_IRREGULAR;
}

static bool _coversHeight(const struct GBAVideoSoftwareRenderer* renderer, const struct GBAVideoSoftwareBackground* bg, int inX) {
	int i;
	for (i = 0; i < TALL_ROWS; ++i) {
		if (_tileIsEmpty(renderer, bg, _mapEntry(renderer, bg, inX, bg->y + i * 8))) {
			return false;
		}
	}
	return true;
}

/* Continues a narrow panel along the left or right side of the screen. Buttons and labels may lie on
 * top of it and stick out of it, so a row of it counts as plain if there is nothing next to it and it
 * repeats. The first and last row are its ends. Returns the width of the panel in tiles. */
static int _continueSidePanel(const struct GBAVideoSoftwareRenderer* renderer, int edgeY, bool right, struct TallCarry* carry) {
	enum { MAX_WIDTH = 5, MIN_REPEATS = 3 };
	const struct GBAVideoSoftwareBackground* bg = &renderer->bg[0];
	if (!bg->enabled || bg->multipalette || (bg->y & 7)) {
		return 0;
	}
	int side = bg->x + (right ? GBA_VIDEO_HORIZONTAL_PIXELS - 1 : 0);
	int step = right ? -8 : 8;
	int inNext = bg->y + (edgeY ? GBA_VIDEO_VERTICAL_PIXELS : 512 - 8);
	int width;
	int i;
	int j;
	int x;
	for (width = 0; width <= MAX_WIDTH && _coversHeight(renderer, bg, side + width * step); ++width) {
		if (!_tileIsEmpty(renderer, bg, _mapEntry(renderer, bg, side + width * step, inNext))) {
			return 0;
		}
	}
	if (!width || width > MAX_WIDTH) {
		return 0;
	}
	bool plain[TALL_ROWS] = { false };
	for (i = 1; i < TALL_ROWS - 1; ++i) {
		plain[i] = _tileIsEmpty(renderer, bg, _mapEntry(renderer, bg, side + width * step, bg->y + i * 8));
	}
	// Use the one closest to the edge
	for (i = 1; i < TALL_ROWS - 1; ++i) {
		int row = edgeY ? TALL_ROWS - 1 - i : i;
		int repeats = 0;
		for (j = 1; plain[row] && j < TALL_ROWS - 1; ++j) {
			for (x = 0; x < width; ++x) {
				int inX = side + x * step;
				if (_mapEntry(renderer, bg, inX, bg->y + row * 8) != _mapEntry(renderer, bg, inX, bg->y + j * 8)) {
					break;
				}
			}
			repeats += plain[j] && x == width;
		}
		if (repeats < MIN_REPEATS) {
			continue;
		}
		for (x = 0; x < width; ++x) {
			int inX = side + x * step;
			int column = (inX >> 3) & 0x3F;
			for (j = 0; j < TALL_MARGIN_ROWS; ++j) {
				carry->entries[j][column] = _mapEntry(renderer, bg, inX, bg->y + row * 8);
			}
			carry->active[column] = true;
		}
		carry->any = true;
		return width;
	}
	return 0;
}

/* BG0 is the UI layer. Off screen it is normally empty, but screen transitions paint it over
 * exactly 160 lines, which would leave strips of map showing. Carry such paint into the margin:
 * the whole line if it covers the full picture, otherwise just the columns made of solid tiles, and
 * those which are part of a panel over the full height, whose pattern is continued.
 * Where the layer does go on off screen, as for windows sliding in, there is nothing to carry.
 * Returns whether the full picture is covered. */
static bool _scanUi(const struct GBAVideoSoftwareRenderer* renderer, int edgeY, struct TallCarry* carry) {
	const struct GBAVideoSoftwareBackground* bg = &renderer->bg[0];
	if (!bg->enabled || bg->multipalette) {
		return false;
	}
	enum TallColumn columns[GBA_VIDEO_HORIZONTAL_PIXELS / 8 + 1];
	int count = (GBA_VIDEO_HORIZONTAL_PIXELS + (bg->x & 7) + 7) / 8;
	int inEdge = edgeY + bg->y;
	int inNext = inEdge + (edgeY ? 8 : -8) + 512;
	bool covered = true;
	int i;
	int j;
	for (i = 0; i < count; ++i) {
		int inX = bg->x + i * 8;
		int column = (inX >> 3) & 0x3F;
		columns[i] = TALL_COLUMN_PARTIAL;
		if (!_tileIsEmpty(renderer, bg, _mapEntry(renderer, bg, inX, inNext))) {
			covered = false;
			continue;
		}
		columns[i] = _continueColumn(renderer, bg, edgeY, inX, carry);

		uint16_t mapData = _mapEntry(renderer, bg, inX, inEdge);
		int row = inEdge & 7;
		uint32_t tileData = _tileRow(renderer, bg, mapData, GBA_TEXT_MAP_VFLIP(mapData) ? 7 - row : row);
		if (!_rowIsOpaque(tileData)) {
			covered = false;
			continue;
		}
		if (tileData != (tileData & 0xF) * 0x11111111U) {
			continue;
		}
		for (j = 0; j < 8 && _tileRow(renderer, bg, mapData, j) == tileData; ++j);
		if (j == 8) {
			for (j = 0; j < TALL_MARGIN_ROWS; ++j) {
				carry->entries[j][column] = mapData;
			}
			carry->active[column] = true;
			carry->any = true;
		}
	}
	int left = _continueSidePanel(renderer, edgeY, false, carry);
	int right = _continueSidePanel(renderer, edgeY, true, carry);
	for (i = 0; i < count; ++i) {
		if (i < left || i >= count - right) {
			columns[i] = TALL_COLUMN_PARTIAL;
		}
	}
	// A plain panel repeats in every column. If one doesn't, it is a window with something in it.
	int start;
	for (start = 0; start < count; start = i + 1) {
		bool plain = true;
		for (i = start; i < count && columns[i] != TALL_COLUMN_PARTIAL; ++i) {
			plain = plain && columns[i] == TALL_COLUMN_CONTINUED;
		}
		for (j = start; plain && j < i; ++j) {
			carry->active[((bg->x >> 3) + j) & 0x3F] = true;
			carry->any = true;
		}
	}
	// A bar along the edge, like some menus, isn't such paint. Leave the map visible beyond it.
	for (i = 0; covered && i < count; ++i) {
		covered = _coversHeight(renderer, bg, bg->x + i * 8);
	}
	return covered;
}

// Whether a column of the picture has been the same for a while when it reaches the bottom
static bool _isUpright(const struct GBAVideoSoftwareRenderer* renderer, int x, mColor color) {
	enum { MIN_HEIGHT = 16 };
	const mColor* last = &renderer->outputBuffer[renderer->outputBufferStride * (GBA_VIDEO_VERTICAL_PIXELS - 1)];
	int i;
	for (i = 1; i < MIN_HEIGHT; ++i) {
		if (last[x - i * renderer->outputBufferStride] != color) {
			return false;
		}
	}
	return true;
}

/* Lettering or icons touching the edge would turn into vertical streaks. If the line is mostly one
 * color, drop short interruptions in it; panels reaching the left or right side are kept, and so
 * are dividing lines at the bottom, where the lines above are known. */
static void _cleanEdge(const struct GBAVideoSoftwareRenderer* renderer, mColor* row, bool bottom) {
	enum { MAX_DETAIL = 32 };
	mColor candidate = row[0];
	int votes = 0;
	int count = 0;
	int x;
	for (x = 0; x < GBA_VIDEO_HORIZONTAL_PIXELS; ++x) {
		if (!votes) {
			candidate = row[x];
		}
		votes += row[x] == candidate ? 1 : -1;
	}
	for (x = 0; x < GBA_VIDEO_HORIZONTAL_PIXELS; ++x) {
		count += row[x] == candidate;
	}
	if (count <= GBA_VIDEO_HORIZONTAL_PIXELS / 2) {
		return;
	}
	int start = 0;
	int last = GBA_VIDEO_HORIZONTAL_PIXELS - 1;
	while (row[start] != candidate) {
		++start;
	}
	while (row[last] != candidate) {
		--last;
	}
	for (x = start; x < last;) {
		int end = x + 1;
		while (end < last && row[end] == row[x]) {
			++end;
		}
		if (end - x < MAX_DETAIL) {
			for (; x < end; ++x) {
				if (!bottom || !_isUpright(renderer, x, row[x])) {
					row[x] = candidate;
				}
			}
		}
		x = end;
	}
}

/* The same for detailed pictures at the bottom, whatever their colors: narrow bits which
 * don't go on upwards are details, and take the color of the closest thing that isn't. */
static void _cleanDetails(const struct GBAVideoSoftwareRenderer* renderer, mColor* row) {
	enum { MAX_DETAIL = 16 };
	mColor cleaned[GBA_VIDEO_HORIZONTAL_PIXELS];
	int16_t left[GBA_VIDEO_HORIZONTAL_PIXELS];
	int anchor = -1;
	int x;
	for (x = 0; x < GBA_VIDEO_HORIZONTAL_PIXELS;) {
		int end = x + 1;
		while (end < GBA_VIDEO_HORIZONTAL_PIXELS && row[end] == row[x]) {
			++end;
		}
		bool wide = end - x >= MAX_DETAIL;
		for (; x < end; ++x) {
			if (wide || _isUpright(renderer, x, row[x])) {
				anchor = x;
			}
			left[x] = anchor;
		}
	}
	if (anchor < 0) {
		return;
	}
	int right = -1;
	for (x = GBA_VIDEO_HORIZONTAL_PIXELS - 1; x >= 0; --x) {
		if (left[x] == x) {
			right = x;
		}
		int source = left[x];
		if (source < 0 || (right >= 0 && right - x < x - source)) {
			source = right;
		}
		cleaned[x] = row[source];
	}
	memcpy(row, cleaned, sizeof(cleaned));
}

// The tile cache is keyed on the map row, so it can be primed with a modified one
static void _primeUi(struct GBAVideoSoftwareRenderer* renderer, int y, const uint16_t* entries, const bool* active) {
	struct GBAVideoSoftwareBackground* ui = &renderer->bg[0];
	int inY = y + ui->y;
	if (inY < 0) {
		inY += 512;
	}
	int x;
	for (x = 0; x < 64; ++x) {
		ui->mapCache[x] = active[x] ? entries[x] : _mapEntry(renderer, ui, x << 3, inY);
	}
	ui->yCache = inY >> 3;
}

void GBAVideoSoftwareRendererTallPrepareLine(struct GBAVideoSoftwareRenderer* renderer, int y) {
	if (!renderer->tallMargin || !renderer->tallInField || (y && y != GBA_VIDEO_VERTICAL_PIXELS - 1)) {
		return;
	}
	// Side panels that go on in the margin may have a border here, which would cut through them
	struct TallCarry carry = { .any = false };
	_continueSidePanel(renderer, y, false, &carry);
	_continueSidePanel(renderer, y, true, &carry);
	if (carry.any) {
		_primeUi(renderer, y, carry.entries[0], carry.active);
	}
}

void GBAVideoSoftwareRendererTallDrawMargin(struct GBAVideoSoftwareRenderer* renderer, int y) {
	if (!renderer->tallMargin || (y >= EDGE_LINES && y < GBA_VIDEO_VERTICAL_PIXELS - EDGE_LINES)) {
		return;
	}
	bool inField = renderer->tallInField && !GBARegisterDISPCNTIsForcedBlank(renderer->dispcnt);
	// Field transitions clip circles by piling everything off screen onto the outermost line, so
	// use the registers and windows of the lines next to it there. Others move odd and even lines in
	// opposite directions, so each half of the margin follows the nearest line of its kind.
	int edgeY = y < EDGE_LINES ? 0 : GBA_VIDEO_VERTICAL_PIXELS - 1;
	if (inField == (y == edgeY)) {
		// Drop what was set up for this line
		renderer->bg[0].yCache = -1;
		return;
	}
	int first = edgeY ? GBA_VIDEO_VERTICAL_PIXELS : -renderer->tallMargin;
	int i;
	int x;

	struct GBAVideoSoftwareBackground* ui = &renderer->bg[0];
	struct TallCarry carry = { .any = false };
	bool covered = inField && _scanUi(renderer, edgeY, &carry);
	if (inField && !covered) {
		for (i = 0; i < renderer->tallMargin; ++i) {
			int marginY = first + i;
			if ((marginY ^ y) & 1) {
				continue;
			}
			if (carry.any) {
				int row = (edgeY ? i : i - renderer->tallMargin + TALL_MARGIN_ROWS * 8) >> 3;
				_primeUi(renderer, marginY, carry.entries[row], carry.active);
			}
			GBAVideoSoftwareRendererDrawLayers(renderer, marginY);
			GBAVideoSoftwareRendererOutputRow(renderer, &renderer->outputBuffer[renderer->outputBufferStride * marginY]);
		}
		if (carry.any) {
			ui->yCache = -1;
		}
		return;
	}

	if (y == EDGE_LINES - 1 || y == GBA_VIDEO_VERTICAL_PIXELS - EDGE_LINES) {
		return;
	}

	mColor* source = &renderer->outputBuffer[renderer->outputBufferStride * first];
	if (renderer->tallFill == GBA_VIDEO_TALL_BLACK && !covered) {
		for (x = 0; x < GBA_VIDEO_HORIZONTAL_PIXELS; ++x) {
			source[x] = 0;
		}
	} else if (!GBARegisterDISPCNTIsForcedBlank(renderer->dispcnt) && GBARegisterDISPCNTGetMode(renderer->dispcnt) == 0 && (renderer->dispcnt & 0x0F00)) {
		// Leave sprites out, so that one touching the edge doesn't get smeared
		bool disableOBJ = renderer->d.disableOBJ;
		renderer->d.disableOBJ = true;
		GBAVideoSoftwareRendererDrawLayers(renderer, edgeY);
		renderer->d.disableOBJ = disableOBJ;
		GBAVideoSoftwareRendererOutputRow(renderer, source);
		_cleanEdge(renderer, source, edgeY != 0);
		if (edgeY) {
			_cleanDetails(renderer, source);
		}
	} else {
		memcpy(source, &renderer->outputBuffer[renderer->outputBufferStride * edgeY], GBA_VIDEO_HORIZONTAL_PIXELS * sizeof(*source));
	}
	for (i = 1; i < renderer->tallMargin; ++i) {
		memcpy(&source[renderer->outputBufferStride * i], source, GBA_VIDEO_HORIZONTAL_PIXELS * sizeof(*source));
	}
}
