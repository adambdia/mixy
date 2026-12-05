#undef NDEBUG
#include <assert.h>
#include <stdio.h>

#include "dial.h"

int main(void)
{
    DialReader reader = {0};
    DialSample sample;
    DialMix mixes[101];
    for (int dial = 0; dial <= 100; dial++) {
        char line[8];
        int length = snprintf(line, sizeof(line), "%d\n", dial);
        for (int i = 0; i < length - 1; i++) {
            assert(!dial_feed(&reader, line[i], &sample));
        }
        assert(dial_feed(&reader, '\n', &sample) && sample.position == dial);
        assert(sample.entered_center == (dial == 49));
        DialMix mix = sample.mix;
        mixes[dial] = mix;
        if (dial) {
            assert(mix.desktop <= mixes[dial - 1].desktop);
            assert(mix.chat >= mixes[dial - 1].chat);
        }
        assert(mix.centered == (dial >= 49 && dial <= 51));
        assert((mix.desktop == 100 && mix.chat == 100) == mix.centered);
    }
    for (int dial = 0; dial <= 100; dial++) {
        assert(mixes[dial].desktop == mixes[100 - dial].chat);
    }
    assert(mixes[0].chat == 0 && mixes[100].desktop == 0);
    assert(mixes[48].chat == 98 && mixes[52].desktop == 98);

    reader = (DialReader){0};
    const char stream[] = "\n6x\n8\0\n99999999999999999999999999999999999\n-5\r\n"
        "  +105 \n51\r\nbad\n49\n48\n50\n";
    int expected[] = {0, 100, 51, 49, 48, 50};
    size_t count = 0;
    for (size_t i = 0; i < sizeof(stream) - 1; i++) {
        if (dial_feed(&reader, stream[i], &sample)) {
            assert(count < sizeof(expected) / sizeof(expected[0]));
            assert(sample.position == expected[count]);
            assert(sample.entered_center == (count == 2 || count == 5));
            count++;
        }
    }
    assert(count == sizeof(expected) / sizeof(expected[0]));
    return 0;
}
