/*
 * md-w6rj: every character in the client's string literals has a glyph in
 * the overlay font, so overlay text never falls back to ImGui's '?'.
 *
 * Usage: test_overlay_glyphs SOURCE... (meson passes the viewer's sources).
 * The scan covers every string literal, log text included: a superset of
 * what the overlay can show, and cheap to keep renderable.
 */
#include "overlay_font.h"

#include <imgui.h>

#include <cstdio>
#include <cstring>
#include <string>

static int failures;

static bool read_file(const char *path, std::string &out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    bool ok = !ferror(f);
    fclose(f);
    return ok;
}

/* Decode one UTF-8 sequence at s[*i]; 0 if invalid. */
static unsigned decode(const std::string &s, size_t *i)
{
    unsigned char c = (unsigned char)s[*i];
    int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    unsigned cp = extra == 3 ? c & 0x07 : extra == 2 ? c & 0x0F : c & 0x1F;
    if (c < 0x80) { ++*i; return c; }
    if (!extra || *i + extra >= s.size()) return 0;
    for (int k = 1; k <= extra; ++k) {
        unsigned char cc = (unsigned char)s[*i + k];
        if ((cc & 0xC0) != 0x80) return 0;
        cp = cp << 6 | (cc & 0x3F);
    }
    *i += extra + 1;
    return cp;
}

static void check_literal(const ImFont *font, const char *path, int line, const std::string &text)
{
    for (size_t i = 0; i < text.size();) {
        size_t at = i;
        unsigned cp = decode(text, &i);
        if (!cp) {
            fprintf(stderr, "FAIL: %s:%d: invalid UTF-8 in a string literal\n", path, line);
            failures++;
            i = at + 1;
        } else if (cp >= 0x80 && (cp > 0xFFFF || !font->FindGlyphNoFallback((ImWchar)cp))) {
            fprintf(stderr, "FAIL: %s:%d: U+%04X (%s) has no overlay glyph; it renders as '?'\n",
                    path, line, cp, text.substr(at, i - at).c_str());
            failures++;
        }
    }
}

/* Walk C/C++/Objective-C source, skipping comments and character literals. */
static void scan(const ImFont *font, const char *path)
{
    std::string src;
    if (!read_file(path, src)) {
        fprintf(stderr, "FAIL: cannot read %s\n", path);
        failures++;
        return;
    }
    int line = 1;
    for (size_t i = 0; i < src.size(); ++i) {
        char c = src[i];
        if (c == '\n') line++;
        else if (c == '/' && i + 1 < src.size() && src[i + 1] == '/') {
            while (i < src.size() && src[i] != '\n') ++i;
            line++;
        } else if (c == '/' && i + 1 < src.size() && src[i + 1] == '*') {
            for (i += 2; i + 1 < src.size() && !(src[i] == '*' && src[i + 1] == '/'); ++i)
                if (src[i] == '\n') line++;
            ++i;
        } else if (c == '"' || c == '\'') {
            std::string text;
            for (++i; i < src.size() && src[i] != c && src[i] != '\n'; ++i) {
                if (src[i] == '\\' && i + 1 < src.size()) ++i;
                else text += src[i];
            }
            if (c == '"') check_literal(font, path, line, text);
        }
    }
}

int main(int argc, char **argv)
{
    ImGui::CreateContext();
    ImFont *font = md_overlay_font_build(ImGui::GetIO().Fonts);

    /* The remap reaches the font's own drawing, not the '?' fallback. */
    const ImFontGlyph *ellipsis = font->FindGlyphNoFallback(0x2026);
    const ImFontGlyph *fallback = font->FindGlyph(0xFFFD);
    if (!ellipsis || ellipsis == fallback || ellipsis != font->FindGlyphNoFallback(0x85)) {
        fprintf(stderr, "FAIL: U+2026 does not draw ProggyClean's ellipsis glyph\n");
        failures++;
    }
    if (!font->FindGlyphNoFallback(0x2014) || !font->FindGlyphNoFallback(0x2019)) {
        fprintf(stderr, "FAIL: U+2014 or U+2019 has no glyph\n");
        failures++;
    }
    if (argc < 2) {
        fprintf(stderr, "FAIL: no sources to scan\n");
        failures++;
    }
    for (int i = 1; i < argc; ++i) scan(font, argv[i]);
    ImGui::DestroyContext();
    if (failures) return 1;
    printf("PASS: overlay glyphs cover %d source files\n", argc - 1);
    return 0;
}
