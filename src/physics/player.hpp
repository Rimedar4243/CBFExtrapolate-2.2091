#pragma once

#include <Geode/Geode.hpp>
#include <cmath>

#include "Geode/cocos/support/CCPointExtension.h"
#include "gjbasegamelayer.hpp"
#include "gravity.hpp"

using namespace geode::prelude;

namespace phys {
void startDashing(PlayerObject *player, DashRingObject *ring);

void stopDashing(PlayerObject *player);

void ringJump(PlayerObject *player, RingObject *ring);

void togglePlayerScale(PlayerObject *player, bool smallSize);

} // namespace phys
