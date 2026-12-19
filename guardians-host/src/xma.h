// xma.h - XMA decoding (xma.cpp): FFmpeg's XMA2 decoder, loaded at run time
#pragma once
#include <cstdint>
#include <vector>

struct XmaDecoder;
bool xma_available();                                        // FFmpeg found and usable (logged once)
XmaDecoder *xma_open(int channels, int rate);                // NULL without FFmpeg
void xma_close(XmaDecoder *d);
// one 2048-byte packet in; the frames it completes are appended to out (interleaved 16-bit); -1 if refused
int xma_decode_packet(XmaDecoder *d, const uint8_t *packet, std::vector<int16_t> &out);
// the input is over: the samples the decoder held back are appended to out, and it starts afresh; how many frames
int xma_decode_end(XmaDecoder *d, std::vector<int16_t> &out);
