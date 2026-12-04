// SPDX-License-Identifier: GPL-2.0-or-later
// Virtual Portal of Power (USB HID 1430:0150) with generated figures.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace rt::portal {

// Loads portal.txt (the player's roster of Skylanders) and places the first one on the portal.
// Missing figure files are created in figures/ the first time a Skylander is used.
void init(const std::string& config_path, const std::string& presets_path, const std::string& figure_dir,
          int generation);  // generation: 0 Spyro's Adventure figures only, 1 + Giants

// Swap the Skylander on the portal for the next (+1) or previous (-1) one in the roster, as if
// lifting one toy off and putting the next on. Safe to call repeatedly; the swap is paced.
void cycle(int direction);

// Name of the Skylander currently on the portal ("" if none).
std::string current();

// Control transfer SET_REPORT (bmRequestType 0x21, bRequest 9): a portal command.
// Returns false if the command is malformed/unknown.
bool command(const uint8_t* data, uint32_t len);

// Interrupt IN poll: fills 32 bytes, returns the reply delay in microseconds.
uint32_t poll(uint8_t out[32]);

// Place / remove figures at runtime (e.g. from a hotkey or overlay).
bool place(const std::string& name);
void remove_slot(int slot);

// ---- in-game menu (any thread) ----
// Changes to what stands on the portal are queued and carried out by the game thread at its next portal
// poll (with the paced lift-off / put-on of a real toy swap); while the game is paused they wait.
struct Figure {
    std::string name;
    std::string group;    // "Air" ... "Undead", or "Specials"
    std::string element;  // the figure's element (Specials too), for colouring
    bool saved;           // its figure file exists (it has progress); otherwise it is created when first used
};
std::vector<Figure> figures();       // every Skylander, grouped by element, then the specials
std::vector<std::string> roster();   // portal.txt: the Skylanders [ and ] switch between
std::string on_portal();             // roster entry standing on (or arriving at) the portal, "" if none
bool swap_pending();                 // a change is queued or a toy swap is still in progress
// Replace the roster (saved to portal.txt). The Skylander on the portal stays if it is still listed;
// otherwise the first one of the new roster is put on (an empty roster leaves the portal empty).
void set_roster(const std::vector<std::string>& names);
void put_on_portal(const std::string& name);  // must be in the roster

// Magic items and Adventure Packs: they stand on the portal next to the Skylander until taken off, and are
// not part of the roster. Their files are in figures\ too. The change is applied at the game's next poll.
struct Item {
    std::string name;
    std::string group;  // "Magic Items" or "Adventure Packs"
    bool on;            // on the portal (or about to be)
};
std::vector<Item> items();  // the items this game knows
void set_item(const std::string& name, bool on);

struct Preset {
    std::string name;
    std::vector<std::string> roster;
};
std::vector<Preset> presets();  // portal_presets.txt, next to portal.txt
void save_preset(const std::string& name, const std::vector<std::string>& roster);  // adds or overwrites
void delete_preset(const std::string& name);
bool rename_preset(const std::string& from, const std::string& to);
void apply_preset(const std::string& name);  // the roster becomes the preset; its first Skylander goes on

}  // namespace rt::portal
