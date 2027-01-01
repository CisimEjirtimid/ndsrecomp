#pragma once

// The buttons of a pad as small pictures, the way the pad in hand prints
// them: a PlayStation's shapes, an Xbox pad's coloured letters, a Nintendo
// pad's own places for them. Drawn from lines, so they are sharp at any size
// and need no font or image. Host only and free of SDL.
//
// In text a symbol is one private character, which the runner's own text
// drawing (ui_canvas.h) turns into the picture.

#include <cstdint>
#include <string>
#include <vector>

#include "input_actions.h"

struct NdsPadSymbol {
    int w = 0, h = 0;
    std::vector<uint32_t> pixels;  // 0xAARRGGBB, straight alpha
};

// Whether there is a picture for a pad code (input_actions.h).
bool nds_pad_symbol_known(int code, NdsPadStyle style);
// The code of a label nds_pad_code_label gives in that style; 0: none.
int nds_pad_code_from_label(const std::string& label, NdsPadStyle style);

// The character standing for it (UTF-8), or the plain label where there is
// no picture.
std::string nds_pad_symbol_text(int code, NdsPadStyle style);
bool nds_pad_symbol_char(int codepoint);

// The picture, `height` pixels high. Kept, so asking again costs nothing.
const NdsPadSymbol& nds_pad_symbol(int code, NdsPadStyle style, int height);
const NdsPadSymbol& nds_pad_symbol_of_char(int codepoint, int height);
// Its width for a height of 1.
float nds_pad_symbol_width(int codepoint);
