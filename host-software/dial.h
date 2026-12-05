#ifndef MIXY_DIAL_H
#define MIXY_DIAL_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    char line[32];
    size_t used;
    bool overflow;
    bool centered;
} DialReader;

typedef struct {
    int desktop;
    int chat;
    bool centered;
} DialMix;

typedef struct {
    int position;
    DialMix mix;
    bool entered_center;
} DialSample;

// Zero the reader for each connection. Feed raw serial bytes in order.
// Only a complete, valid line produces a sample and updates the center state.
bool dial_feed(DialReader *reader, char byte, DialSample *sample);

#endif
