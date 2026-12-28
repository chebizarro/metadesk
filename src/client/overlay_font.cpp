/*
 * metadesk — overlay_font.cpp
 *
 * ProggyClean draws the Windows-1252 punctuation (… — ‘ ’ “ ” • ™ ‹ ›) at
 * 0x80-0x9F, where Unicode has C1 control codes, so text such as
 * "Starting…" rendered U+2026 as ImGui's '?' fallback (md-w6rj). Map each
 * Unicode code point onto the glyph the font already has.
 */
#include "overlay_font.h"

#include <imgui.h>

namespace {
struct Remap { ImWchar unicode, cp1252; };
const Remap cp1252_punctuation[] = {
    {0x20AC, 0x80}, {0x201A, 0x82}, {0x0192, 0x83}, {0x201E, 0x84}, {0x2026, 0x85},
    {0x2020, 0x86}, {0x2021, 0x87}, {0x02C6, 0x88}, {0x2030, 0x89}, {0x0160, 0x8A},
    {0x2039, 0x8B}, {0x0152, 0x8C}, {0x017D, 0x8E}, {0x2018, 0x91}, {0x2019, 0x92},
    {0x201C, 0x93}, {0x201D, 0x94}, {0x2022, 0x95}, {0x2013, 0x96}, {0x2014, 0x97},
    {0x02DC, 0x98}, {0x2122, 0x99}, {0x0161, 0x9A}, {0x203A, 0x9B}, {0x0153, 0x9C},
    {0x017E, 0x9E}, {0x0178, 0x9F},
};
}

ImFont *md_overlay_font_build(ImFontAtlas *atlas)
{
    ImFont *font = atlas->AddFontDefault();
    unsigned char *pixels;
    int width, height;
    /* Remapping needs the built font; the renderer converts this alpha
     * texture to RGBA when it uploads the atlas. */
    atlas->GetTexDataAsAlpha8(&pixels, &width, &height);
    for (const Remap &r : cp1252_punctuation)
        if (font->FindGlyphNoFallback(r.cp1252)) font->AddRemapChar(r.unicode, r.cp1252, true);
    return font;
}
