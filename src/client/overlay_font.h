/*
 * metadesk — overlay_font.h
 * The overlay's font: ImGui's built-in ProggyClean, with its Windows-1252
 * punctuation reachable by Unicode code point.
 */
#pragma once

struct ImFont;
struct ImFontAtlas;

/* Add the overlay font to atlas and build it; returns the font. Overlay text
 * may use any code point this font has a glyph for (tests/test_overlay_glyphs). */
ImFont *md_overlay_font_build(ImFontAtlas *atlas);
