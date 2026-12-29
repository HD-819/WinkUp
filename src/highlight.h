#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>

namespace highlight {

// Shows a click-through, topmost, rounded translucent highlight box around rect_px
// using hex color like "#ffdf5d".
void show(HINSTANCE hInst, RECT rect_px, const std::string& hex_color);

// Hides the highlight box if visible.
void hide();

} // namespace highlight
