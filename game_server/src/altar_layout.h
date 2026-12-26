#ifndef GAME_SERVER_ALTAR_LAYOUT_H_
#define GAME_SERVER_ALTAR_LAYOUT_H_

#include <string>

#include "game_server/src/gameplay_config.h"

namespace network_example::game_server {

// The altars of a generated map, drawn from its seed (a rule's `altars:`,
// GameRuleAltarsConfig). Two steps, since the map must hold as many places as
// there are altars before anyone knows where those are.

// Why the rule's altars cannot be drawn on this level's terrain, whatever the
// seed; empty when they can.
std::string validate_altars(const GameServerGameplayConfig& config, const GameRuleAltarsConfig& altars);

// Before the map: from terrain.seed, how many altars of each function, and how
// many of them the terrain must put on the ground and on the canopy. A level
// without `altars:` is left as it is. So is one whose seed is not known -- a
// client given a random map's recipe -- which has no use for its rules.
bool roll_altars(GameServerGameplayConfig* config, std::string* error);

// After it, with level_sites filled: a node for each altar, at the end of its
// rule. `entrance` is where the players come in. Throws when the map does not
// have the places.
void place_altars(GameServerGameplayConfig* config, const KernelVec3& entrance);

}  // namespace network_example::game_server

#endif  // GAME_SERVER_ALTAR_LAYOUT_H_
