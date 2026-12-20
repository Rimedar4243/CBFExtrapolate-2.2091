#include "object.hpp"

#include <Geode/Geode.hpp>

namespace phys {
bool activatedPlatformer(EnhancedGameObject *object, bool isPlatformer) {
  if (!isPlatformer) {
    if (object->m_isMultiActivate) {
      return true;
    }
  } else if (object->m_isNoMultiActivate) {
    return true;
  }

  return false;
}

// The hard-coded 2.2081 offset of EnhancedGameObject::hasBeenActivatedByPlayer
// was removed: it was never called, is wrong on 2.2091 and meaningless outside
// Windows. The check below reads the activation flags directly.

// this doesn't work in trajectory for some odd reason
bool hasBeenActivatedByPlayer(PlayerObject *player,
                              EnhancedGameObject *object) {
  bool activatedPlatformer =
      phys::activatedPlatformer(object, player->m_isPlatformer);
  if (activatedPlatformer) {
    return false;
  }

  if (!player->m_isSecondPlayer) {
    return object->m_activatedByPlayer1;
  }

  return object->m_activatedByPlayer2;
}
} // namespace phys
