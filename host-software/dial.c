#include "dial.h"

#include <ctype.h>
#include <stdlib.h>

enum { DIAL_MAX = 100, CENTER_LOW = 49, CENTER_HIGH = 51 };

bool dial_feed(DialReader *reader, char byte, DialSample *sample)
{
    if (byte != '\n') {
        if (reader->used < sizeof(reader->line) - 1) {
            reader->line[reader->used++] = byte;
        } else {
            reader->overflow = true;
        }
        return false;
    }

    size_t length = reader->used;
    bool discard_line = reader->overflow || !length;
    reader->used = 0;
    reader->overflow = false;
    if (discard_line) {
        return false;
    }
    reader->line[length] = '\0';
    char *end;
    long value = strtol(reader->line, &end, 10);
    if (end == reader->line) {
        return false;
    }
    while (isspace((unsigned char)*end)) {
        end++;
    }
    if (end != reader->line + length) {
        return false;
    }
    if (value < 0) {
        value = 0;
    } else if (value > DIAL_MAX) {
        value = DIAL_MAX;
    }

    int position = (int)value;
    DialMix mix = {
        .desktop = 100,
        .chat = 100,
        .centered = position >= CENTER_LOW && position <= CENTER_HIGH,
    };
    // Scale each side to the edge of the center range, rounding to whole percent.
    if (position < CENTER_LOW) {
        mix.chat = (position * 100 + CENTER_LOW / 2) / CENTER_LOW;
    } else if (position > CENTER_HIGH) {
        int span = DIAL_MAX - CENTER_HIGH;
        mix.desktop = ((DIAL_MAX - position) * 100 + span / 2) / span;
    }
    *sample = (DialSample){
        .position = position,
        .mix = mix,
        .entered_center = mix.centered && !reader->centered,
    };
    reader->centered = mix.centered;
    return true;
}
