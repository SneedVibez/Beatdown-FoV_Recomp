// A PC controller's sticks as the game expects a DualShock 2's. The game ignores a stick until half way (64 of 127),
// walks from there, and runs only at the very end (126.8 of 127): right for the DualShock 2, whose sticks report their end
// well before they reach it, but not for a PC controller, which reports where the stick really is. Here a light push
// already walks, and most of the way runs; the camera's stick turns in proportion over its whole travel.
#pragma once
#include "bozo/libs/pad.h"
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace bd
{
    class Sticks
    {
    public:
        void shape(bozo::libs::PadInputState &s)
        {
            stick(s.lx, s.ly, left_, 0.80f, 0.72f);
            stick(s.rx, s.ry, right_, 0.95f, 0.95f);
        }

    private:
        struct State
        {
            bool moving = false, full = false;
        } left_, right_;
        // fullAt: how far counts as all the way; it then stays so down to keepFull (no flicker between walking and running).
        static void stick(uint8_t &x, uint8_t &y, State &s, float fullAt, float keepFull)
        {
            constexpr float kStart = 0.18f, kStop = 0.12f, kGameStart = 0.53f;
            const float dx = (x - 127.5f) / 127.5f, dy = (y - 127.5f) / 127.5f, far = std::sqrt(dx * dx + dy * dy);
            s.moving = far > (s.moving ? kStop : kStart);
            s.full = s.moving && far > (s.full ? keepFull : fullAt);
            if (!s.moving)
            {
                x = y = 0x80;
                return;
            }
            // Full is a little past the end, so that rounding never leaves it short on a diagonal.
            const float wanted = s.full ? 1.012f : kGameStart + (0.97f - kGameStart) * std::clamp((far - kStop) / (fullAt - kStop), 0.0f, 1.0f);
            auto byte = [&](float d) { return static_cast<uint8_t>(std::clamp(std::lround(128.0f + d / far * wanted * 127.0f), 0l, 255l)); };
            x = byte(dx);
            y = byte(dy);
        }
    };
    // Player 1's devices with their sticks shaped.
    class ShapedPad final : public bozo::libs::PadInput
    {
    public:
        explicit ShapedPad(bozo::libs::PadInput &devices) : devices_(devices) {}
        void read(uint32_t frame, int player, bozo::libs::PadInputState &out) override
        {
            devices_.read(frame, player, out);
            if (player >= 0 && player < 4)
                sticks_[player].shape(out);
        }
        void rumble(int player, bool small, uint8_t large) override { devices_.rumble(player, small, large); }

    private:
        bozo::libs::PadInput &devices_;
        Sticks sticks_[4];
    };
}
