// The pad's buttons as pictures: every style, text round trips, colours.
#include "pad_symbols.h"

#include <cstdio>

namespace {
int failures = 0;
void expect(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", what);
        ++failures;
    }
}
int decode(const std::string& s) {
    return s.size() == 3 ? (s[0] & 15) << 12 | (s[1] & 63) << 6 | (s[2] & 63) : 0;
}
}  // namespace

int main() {
    using S = NdsPadStyle;
    for (const S style : {S::Xbox, S::PlayStation, S::Nintendo})
        for (int code = 1; code < NdsInputActions::kPadCodes; ++code) {
            const std::string label = nds_pad_code_label(code, style);
            if (nds_pad_code_name(code).empty()) continue;
            const int back = nds_pad_code_from_label(label, style);
            expect(nds_pad_code_label(back, style) == label, "label to code");
            if (!nds_pad_symbol_known(code, style)) {
                expect(nds_pad_symbol_text(code, style) == label, "no picture: the label");
                continue;
            }
            const int c = decode(nds_pad_symbol_text(code, style));
            expect(nds_pad_symbol_char(c), "its own character");
            const NdsPadSymbol& s = nds_pad_symbol_of_char(c, 32);
            expect(&s == &nds_pad_symbol(code, style, 32), "character to picture");
            expect(s.h == 32 && s.w >= 32 && s.pixels.size() == size_t(s.w) * s.h, "its size");
            bool solid = false;
            for (const uint32_t p : s.pixels) solid = solid || p >> 24 == 255;
            expect(solid && s.pixels[0] >> 24 == 0, "drawn, its corner clear");
        }
    expect(nds_pad_code_from_label("Cross", S::PlayStation) == 1 &&
               nds_pad_code_from_label("Cross", S::Xbox) == 0, "a cross is PlayStation's");
    expect(nds_pad_code_from_label("B", S::Xbox) == 2 &&
               nds_pad_code_from_label("B", S::Nintendo) == 1, "B by its place");
    expect(nds_pad_symbol(1, S::Xbox, 32).pixels != nds_pad_symbol(1, S::PlayStation, 32).pixels,
           "styles differ");
    expect(!nds_pad_symbol_char('A') && !nds_pad_symbol_char(0xE000), "no other character");
    if (!failures) std::puts("pad symbols: ok");
    return failures ? 1 : 0;
}
