#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ps2::state {
class Stream;
}

namespace ps2::iop::sio2 {

void state(ps2::state::Stream &s);

// PS2_MULTITAP=1, from ps2::read_switches() after switches.txt is in the environment: the first controller port has a
// multitap with four slots, and the four host pads fill them. With the switch off the two controller ports work as before.
void read_switches();
bool multitap_enabled();

void reset();
std::uint32_t read(std::uint32_t a);
void write(std::uint32_t a, std::uint32_t v);
void arm_dma(int channel, std::uint32_t madr, std::uint32_t block_words, std::uint32_t blocks);
void set_buttons(int pad, std::uint16_t pressed_mask);
void set_axis(int pad, int axis, std::uint8_t value);
void set_pressure(int pad, int button, std::uint8_t value);
void set_connected(int pad, bool connected);
std::uint16_t rumble(int pad);
// For native pad code (ps2/native.hpp): a host pad as it is latched for this frame, and the motors as rumble() gives them
// to the window (small motor in bit 0, large motor's strength in bits 8-15).
struct HostPad {
    bool connected = false;
    std::uint16_t buttons = 0;
    std::uint8_t axes[4] = {0x80, 0x80, 0x80, 0x80};
    std::uint8_t pressure[16] = {};
};
HostPad host_pad_state(int pad);
void set_host_rumble(int pad, std::uint16_t motors);
void flush_cards();
void flush_cards_now(bool hurry);
bool card_image(std::vector<std::uint8_t> &out, bool wait);
// The card in the slot is to be taken as put in anew: its terminator byte becomes 0x66. Measured with Splashdown 2's MCMAN: it sets the
// terminator to 0x55 itself and asks for it with every probe (command 0x11); on 0x66 it probes five times, then reads the card anew
// and reports a changed card, while 0x55 (what this function wrote at first) changes nothing. For a save state that is loaded next to a card with other contents than the one it
// was saved with: the driver in the state would go on trusting what it had read from the old card.
void card_reinserted();
// a card image (16384 pages of 528 bytes): what is wrong with it, empty when it is whole; the 16 spare bytes of a page's 512 data bytes
std::string card_problem(const std::uint8_t *data, std::size_t size);
void page_ecc(const std::uint8_t *data, std::uint8_t *spare);

}
