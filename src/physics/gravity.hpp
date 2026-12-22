#pragma once

#include <Geode/Geode.hpp>

using namespace geode::prelude;

namespace phys {
void flipGravityInner(PlayerObject *player, bool gravity);
void flipGravity(PlayerObject *player, bool gravity);

// Dual mode with linked gravity: a predicted flip of one player also flips the
// other one, the opposite way round.
struct LinkedFlip {
  bool pending = false;
  bool upsideDown = false; // of the other player
};
inline LinkedFlip linkedFlip;
void propellPlayer(PlayerObject *player, float force, bool playBumpEffect,
                   int p2);
void bumpPlayer(PlayerObject *player, float force, int p2, bool playBumpEffect,
                GameObject *object);
} // namespace phys
