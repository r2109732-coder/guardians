// gx_hudvideo.inl - the HUD's video box (mission briefings beside the motion tracker): its first video never showed.
// The game draws these videos into a 384x384 target and hands it out through a table of "render texture" slots. Slot 1 is
// filled when the renderer first draws a video, once per session. The HUD measures the box's picture when the box opens:
// with the slot still empty it measured the 1x1 stand-in instead, and kept that size - the video was drawn as a dot in the
// middle of an empty box until it ended. Which of the two came first was a race between the game's threads; any later box
// in the same session was right. Here the slot is filled before a box can open, with the game's own function, on the
// thread that presents (the one that fills it otherwise). It is also kept on the target the game uses now: the game can
// make its render surfaces again, and never refreshes the slot.
// GUARDIANS_HUD_VIDEO=0: as before.
// Included by gx.cpp before gx_present_array.
static void hud_video_slot() {
    static int state = -1;                        // -1 not looked at yet, 0 off, 1 waiting to fill it, 2 filled
    if (!state) return;
    const uint64_t GAME = 0x140000000ull;
    const uint64_t FILL = GAME + 0x223ebfc;       // int fill(slot, -, -, -, frame): the slot's handle, or -1
    static uint8_t *const *const table = (uint8_t *const *)(GAME + 0x61b95a8);       // ... the records at [+0x58], 32 bytes each
    static void *volatile *const surface = (void *volatile *)(GAME + 0x532eb78);     // the target in use now: its view to draw into,
    static volatile uint32_t *const tex = (volatile uint32_t *)(GAME + 0x462dae4);   // its texture handle,
    static volatile uint32_t *const tex2 = (volatile uint32_t *)(GAME + 0x462dae0);  // and a second texture's
    static volatile uint32_t *const slot = (volatile uint32_t *)(GAME + 0x532eb84);  // slot 1's handle (-1: empty)
    static volatile uint32_t *const frame = (volatile uint32_t *)(GAME + 0x4545e9c);
    if (state < 0) {
        const uint64_t CODE_HASH = 0x3ecec08dd769080dull;   // fnv of the function's first 18 bytes in the build these addresses are for
        char v[8] = {};
        bool want = !(env_get("GUARDIANS_HUD_VIDEO", v, sizeof v) && v[0] == '0');
        bool known = readable((const void *)FILL, 18) && fnv(1469598103934665603ull, (const void *)FILL, 18) == CODE_HASH;
        state = want && known;
        if (!state) { hlog("own: HUD video box: left as it is (%s)", want ? "not the game build this is for" : "GUARDIANS_HUD_VIDEO=0"); return; }
    }
    static int ready;
    if (!*surface || *tex == 0xffffffffu || *tex2 == 0xffffffffu || !*table) { ready = 0; return; }   // the surfaces are not made (yet)
    if (*slot == 0xffffffffu) {
        if (state != 1 || ++ready < 30) return;   // (a moment after they are)
        int got = ((int (*)(int, int, int, int, uint32_t))FILL)(1, 0, 0, 0, *frame);
        hlog("own: HUD video box: its texture slot filled ahead (handle %x, thread %lu)", (unsigned)got, (unsigned long)GetCurrentThreadId());
        state = 2;
        return;
    }
    state = 2;
    uint8_t *r = *(uint8_t *const *)(*table + 0x58);
    if (!r) return;
    r += (size_t)(*slot & 0xffff) * 32;
    if (*(uint32_t *)(r + 12) == *tex && *(uint32_t *)(r + 16) == *tex2 && *(void **)(r + 24) == *surface) return;
    *(uint32_t *)(r + 12) = *tex;
    *(uint32_t *)(r + 16) = *tex2;
    *(void **)(r + 24) = *surface;
    hlog("own: HUD video box: the game made its render surfaces again, the texture slot follows");
}
