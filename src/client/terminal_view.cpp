#include "terminal_view.h"
#include "imgui.h"

#include <algorithm>

static char *utf8(char *out, uint32_t cp)
{
    if (cp < 0x80) *out++ = (char)cp;
    else if (cp < 0x800) {
        *out++ = (char)(0xc0 | cp >> 6);
        *out++ = (char)(0x80 | (cp & 63));
    } else {
        if (cp >= 0x10000) {
            *out++ = (char)(0xf0 | cp >> 18);
            *out++ = (char)(0x80 | ((cp >> 12) & 63));
        } else *out++ = (char)(0xe0 | cp >> 12);
        *out++ = (char)(0x80 | ((cp >> 6) & 63));
        *out++ = (char)(0x80 | (cp & 63));
    }
    return out;
}

static ImU32 color(VTermScreen *screen, VTermColor c)
{
    vterm_screen_convert_color_to_rgb(screen, &c);
    return IM_COL32(c.rgb.red, c.rgb.green, c.rgb.blue, 255);
}

void md_terminal_draw(MdTerminalView *t)
{
    t->w = t->h = 0;
    if (!t->visible) return;
    ImGui::SetNextWindowSize(ImVec2(650, 390), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(410, 25), ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Host terminal", &t->visible, ImGuiWindowFlags_NoScrollbar |
                      ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNav)) {
        if (t->status) ImGui::TextUnformatted(t->status);
        if (t->input_full) ImGui::TextUnformatted("Input backlog full; some keystrokes were dropped");
        if (t->screen) {
            ImVec2 pos = ImGui::GetCursorScreenPos(), size = ImGui::GetContentRegionAvail();
            float width = ImGui::CalcTextSize("M").x, height = ImGui::GetTextLineHeight();
            t->x = pos.x; t->y = pos.y;
            t->w = size.x; t->h = size.y;
            t->want_cols = std::clamp((int)(size.x / width), (int)MD_TERM_MIN_COLS, (int)MD_TERM_MAX_COLS);
            t->want_rows = std::clamp((int)(size.y / height), (int)MD_TERM_MIN_ROWS, (int)MD_TERM_MAX_ROWS);
            auto *draw = ImGui::GetWindowDrawList();
            ImVec2 end(pos.x + size.x, pos.y + size.y);
            draw->PushClipRect(pos, end, true);
            draw->AddRectFilled(pos, end, IM_COL32(0, 0, 0, 255));
            int rows, cols;
            vterm_get_size(t->vt, &rows, &cols);
            for (int y = 0; y < rows && y * height < size.y; ++y) {
                for (int x = 0; x < cols && x * width < size.x; ++x) {
                    VTermScreenCell cell{};
                    if (!vterm_screen_get_cell(t->screen, VTermPos{y, x}, &cell) ||
                        cell.chars[0] == UINT32_MAX) continue;
                    ImVec2 at(pos.x + x * width, pos.y + y * height);
                    auto fg = cell.attrs.reverse ? cell.bg : cell.fg;
                    auto bg = cell.attrs.reverse ? cell.fg : cell.bg;
                    draw->AddRectFilled(at, ImVec2(at.x + width * std::max(1, (int)cell.width),
                                                  at.y + height), color(t->screen, bg));
                    char bytes[VTERM_MAX_CHARS_PER_CELL * 4], *last = bytes;
                    for (uint32_t cp : cell.chars) {
                        if (!cp) break;
                        if (cp <= 0x10ffff) last = utf8(last, cp);
                    }
                    if (last != bytes) draw->AddText(at, color(t->screen, fg), bytes, last);
                }
            }
            if (t->focused) {
                VTermPos cursor;
                vterm_state_get_cursorpos(vterm_obtain_state(t->vt), &cursor);
                ImVec2 at(pos.x + cursor.col * width, pos.y + (cursor.row + 1) * height);
                draw->AddLine(at, ImVec2(at.x + width, at.y), IM_COL32_WHITE);
            }
            draw->PopClipRect();
        }
    }
    if (!t->w || !t->visible) t->focused = t->focus_pending = false;
    md_terminal_resolve_focus(t, ImGui::IsWindowHovered());
    if (!ImGui::IsWindowFocused() && !ImGui::IsMouseClicked(ImGuiMouseButton_Left))
        t->focused = false;
    ImGui::End();
}
