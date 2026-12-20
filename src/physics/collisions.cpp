#include "collisions.hpp"

#include <Geode/Enums.hpp>
#include <Geode/Geode.hpp>

#include "bot/bot.hpp"
#include "gravity.hpp"
#include "player.hpp"
#include "trajectory/trajectory.hpp"

namespace phys {
int checkPlayerCollisions(GJBaseGameLayer *gameLayer, PlayerObject *player) {
  // bool wasJustTeleported = player->m_wasTeleported;
  player->m_wasTeleported = false;
  player->m_usedRingThisStep = false;
  player->m_collidedTopMinY = 0.0;
  player->m_collidedBottomMaxY = 0.0;
  player->m_collidedLeftMaxX = 0.0;
  player->m_collidedRightMinX = 0.0;

  player->m_wasOnSlope = player->m_isOnSlope;
  player->m_isOnSlope = false;

  bool isOnGround = player->m_touchingGround;
  player->m_wasTouchingGround = isOnGround;
  if (isOnGround && !player->m_forcedSlideLeft &&
      !player->m_forcedSlideRight && player->m_slopeJumpCount > 0) {
    player->m_slopeJumpCount = 0;
    player->m_slopeJumpResetTime = player->m_totalTime;
  }

  if (player->m_noPotentialSlope) {
    player->m_currentPotentialSlope = nullptr;
  }
  [[maybe_unused]] GameObject *addedSlope;
  player->m_noPotentialSlope = true;
  player->m_potentialSlopeMap.clear();
  GameObject *currentSlope = player->m_currentPotentialSlope;
  if (currentSlope) {
    player->m_potentialSlopeMap.insert(
        {currentSlope->m_uniqueID, currentSlope});
    addedSlope = currentSlope;
  }

  currentSlope = player->m_currentSlope;
  if (currentSlope) {
    player->m_potentialSlopeMap.insert(
        {currentSlope->m_uniqueID, currentSlope});
    addedSlope = currentSlope;
  }

  float someValue = 0.0;
  float vehicleSize = player->m_vehicleSize;
  float unkAngle = player->m_unkAngle1;
  if (vehicleSize != 1.0) {
    someValue = (1.0 - vehicleSize) * unkAngle * 0.5;
  }
  float unkAngleHalved = unkAngle * 0.5;
  float angleTransformed = (unkAngleHalved + 90.0) - someValue;

  bool groundExists =
      !gameLayer->m_gameState.m_isFreeMode &&
      (player->m_isShip || player->m_isBird || player->m_isDart ||
       player->m_isSwing || player->m_isBall || player->m_isSpider ||
       gameLayer->m_gameState.m_isDualMode);

  // bool isOutOfBounds = player->m_isOutOfBounds;
  player->m_isOutOfBounds = false;

  [[maybe_unused]] bool exceededBounds = false;

  if (gameLayer->m_isPlatformer) {
    auto playerPosition = player->getPosition();
    if (playerPosition.x < -30.0) {
      player->m_platformerXVelocity = 0.0;
      player->setPosition({-30.0, playerPosition.y});
    }
  } else if (player->m_isGoingLeft) {
    exceededBounds = player->getPosition().x < -30.0;
  }

  if (angleTransformed <= player->getPosition().y ||
      (groundExists &&
       (player->m_isShip || player->m_isBird || player->m_isDart ||
        player->m_isSwing || player->m_isBall || player->m_isSpider ||
        gameLayer->m_gameState.m_isDualMode))) {
    if (player->getPosition().y >
        (float)(someValue + gameLayer->m_maxGameplayY)) {
      exceededBounds = true;
    }
  } else if (player->m_isUpsideDown) {
    if (player->m_lastFlipTime != 0 &&
        player->m_totalTime - player->m_lastFlipTime < 0.1) {
      auto playerPosition = player->getPosition();
      player->setPosition({-1.0842022e-19, playerPosition.x});
      player->hitGround(nullptr, true);
#ifndef GEODE_IS_IOS
      // no iOS address for PlayerObject::updateCollide in the 2.2091 bindings
      // yet; this only runs on the fake (visual) player, so skipping it there
      // only loses the collision-log bookkeeping for this rare case.
      player->updateCollide(PlayerCollisionDirection::Top, nullptr);
#endif
      player->m_touchingGround = false;
      return 0;
    }
    exceededBounds = true;
  } else if (!player->m_isRising) {
    // i don't know
  }

  if (!groundExists || player->m_wasTeleported) {
    // some goto
  }

  // TODO
  return 0;
}

int collidedWithObjectInternal(PlayerObject *player, float, GameObject *object,
                               CCRect *p4, bool) {
  [[maybe_unused]] bool holdingLeft = player->m_holdingLeft;
  [[maybe_unused]] bool holdingRight = player->m_holdingLeft;
  if (player->m_leftPressedFirst) {
    holdingRight = false;
  } else {
    holdingLeft = false;
  }

  GameObject *someObj = nullptr;
  cocos2d::CCRect playerRect;
  // cocos2d::CCRect objectRect =
  //     object ? object->getObjectRect() : cocos2d::CCRect{0, 0, 0, 0};
  if (p4->equals(cocos2d::CCRect{0.0, 0.0, 0.0, 0.0})) {
    someObj = object;
    playerRect = player->getObjectRect();
    if (object) {
      *p4 = object->getObjectRect();
      playerRect = object->getObjectRect(); // yea idk either
    }
  } else {
    someObj = nullptr;
    playerRect = player->getObjectRect();
  }

  float unk1 = 5.0;
  if (!player->m_isPlatformer || player->m_wasOnSlope || player->m_isOnSlope) {
    unk1 = 10.0;
  }
  unk1 = player->m_stateScale > 0 ? 15.0 : unk1;

  double unk2 = player->m_isUpsideDown ? -unk1 : unk1;
  if ((player->m_isShip || player->m_isBird || player->m_isDart ||
       player->m_isSwing) &&
      !player->m_isPlatformer) {
    unk2 = player->m_isUpsideDown ? -6.0 : 6.0;
  }
  if (player->m_wasOnSlope) {
    unk2 = unk2 + (player->m_isUpsideDown ? -1.0 : 1.0) * player->unk_584;
  }

  // bool idk = false;
  if (someObj) {
    // idk = someObj->m
  }

  return 0;
}

void preSlopeCollision(PlayerObject *player, float dt, GameObject *slope) {
  if (slope->m_uniqueID == player->m_collidingWithSlopeId)
    return;

  cocos2d::CCRect playerRect = player->getObjectRect();
  cocos2d::CCRect slopeRect = slope->getObjectRect();

  int slopeDir = slope->m_slopeDirection;

  [[maybe_unused]] bool someBool = false;

  bool unk1 = false;
  if ((slopeDir < 5) || slopeDir == 6) {
    unk1 = true;
  }

  [[maybe_unused]] bool unk2 = false;
  if ((slopeDir < 7) && ((0x6aU >> (slopeDir & 0x1f) & 1) != 0)) {
    unk2 = true;
  }

  float unk3 = 5.0;
  if (!player->m_isPlatformer ||
      (!player->m_wasOnSlope && !player->m_isOnSlope)) {
    unk3 = 0.0;
  }

  cocos2d::CCPoint pos = slope->getRealPosition();
  cocos2d::CCPoint diff = pos - slope->m_lastPosition;

  if (player->m_isSideways) {
    diff.x = diff.y;
  }

  float playerSpeed = player->m_playerSpeed * player->m_speedMultiplier * dt;
  float slopePosX = slope->getPosition().x;
  int unk4 = 0;
  if (unk1) {
    if ((!player->m_isGoingLeft || player->m_isPlatformer ||
         diff.x < playerSpeed) &&
        slopePosX < slopeRect.origin.x) {
      unk4 = (!player->m_isGoingLeft || player->m_isPlatformer) ? 0 : 1;
      unk3 += unk4;
      float heightDiff = slopeRect.size.height - (unk3 * 2);
      playerSpeed = slopeRect.origin.x;
      cocos2d::CCRect newPlayerRect = {playerSpeed, unk3 + slopeRect.origin.y,
                                       1.0, heightDiff};
      someBool = true;
      if (newPlayerRect.intersectsRect(playerRect)) {
        player->collidedWithObjectInternal(dt, slope, newPlayerRect, false);
      }
    }
  } else if (player->m_isGoingLeft || player->m_isPlatformer ||
             (playerSpeed < diff.x)) {
    playerSpeed = slopeRect.getMaxX();
    if (playerSpeed < slopePosX) {
      unk4 = (!player->m_isGoingLeft && !player->m_isPlatformer) ? 1 : 0;
      playerSpeed = (slopeRect.size.width + slopeRect.origin.x) - 1.0;
      unk3 += unk4;
      float heightDiff = slopeRect.size.height - (unk3 * 2);
      cocos2d::CCRect newPlayerRect = {playerSpeed, unk3 + slopeRect.origin.y,
                                       1.0, heightDiff};
      someBool = true;
      if (newPlayerRect.intersectsRect(playerRect)) {
        player->collidedWithObjectInternal(dt, slope, newPlayerRect, false);
      }
    }
  }
}

void collidedWithSlopeInternal(PlayerObject *) {}

void activateForTrajectory(EffectGameObject *obj, PlayerObject *player) {
  auto bot = Bot::get();

  bot->trajectory().rememberActivatedObject(obj, player);
}

void bumpPlayerFromGJBGL(GJBaseGameLayer *pl, PlayerObject *player,
                         EffectGameObject *object) {
  if (pl->canBeActivatedByPlayer(player, object)) {
    // cocos2d::CCPoint p = cocos2d::CCPoint{0, -10};
    cocos2d::CCPoint objPos = object->getPosition();

    player->m_lastPortalPos = objPos;
    activateForTrajectory(object, player);
    float force = 1.0;

    if (object->m_objectType == GameObjectType::PinkJumpPad) {
      if (player->m_isShip) {
        force = 0.35;
      } else if (player->m_isBird) {
        force = 0.4;
      } else if (player->m_isBall) {
        force = 0.7;
      } else if (player->m_isSpider) {
        force = 0.7;
      } else {
        force = 0.65;
      }
    } else if (object->m_objectType == GameObjectType::RedJumpPad) {
      if (player->m_isShip) {
        if (player->m_vehicleSize >= 1.0) {
          force = 0.63;
        } else {
          force = 0.95;
        }
      } else if (player->m_isBird) {
        if (player->m_vehicleSize >= 1.0) {
          force = 0.6;
        } else {
          force = 0.98;
        }
      } else {
        force = 1.25;
      }
    }
    player->m_lastActivatedPortal = object;
    phys::bumpPlayer(player, force, static_cast<int>(object->m_objectType),
                     false, object);
  }
}

// int handleRotatedCollisionInternal(
//     PlayerObject* player,
//     float dt,
//     GameObject* object,
//     cocos2d::CCRect* rect,
//     bool p3,
//     bool p4,
//     bool isSlope
// ) {
//     cocos2d::CCPoint p1 = player->getPosition();
//     player->rotateGameplayObject(object);
//     for (auto& obj : player->m_maybeRotatedObjectsMap) {
//         player->rotateGameplayObject(obj.second);
//     }

//     int ret = 0;
//     if (isSlope) {
//         player->collidedWithSlopeInternal(dt, object, p4);
//     } else {
//         ret = player->collidedWithObjectInternal(dt, object, *rect, p3);
//     }

//     cocos2d::CCPoint newPos = {
//         player->getPosition().y - p1.y + p1.x,
//         p1.y - player->getPosition().x + p1.x,
//     };
//     player->setPosition(newPos);
//     player->unrotateGameplayObject(object);
//     for (auto& obj : player->m_maybeRotatedObjectsMap) {
//         player->unrotateGameplayObject(obj.second);
//     }

//     return ret;
// }

// The hard-coded 2.2081 offsets for PlayerObject::getOrientedBox /
// updateOrientedBox were removed: they were never called, are wrong on 2.2091
// and meaningless outside Windows. The bindings' own (virtual) getOrientedBox /
// updateOrientedBox are used below instead.

// Speed portals: player speed and the matching horizontal multiplier (the known
// 251.2 / 311.6 / 387.4 / 468 / 576 units per second). Only these two
// fields are set, and only on the fake player; the layer's own speed is real
// game state and stays untouched.
static bool applySpeedPortal(PlayerObject *player, int objectID) {
  switch (objectID) {
  case 200:
    player->m_playerSpeed = 0.7f;
    player->m_speedMultiplier = 5.98;
    return true;
  case 201:
    player->m_playerSpeed = 0.9f;
    player->m_speedMultiplier = 5.77;
    return true;
  case 202:
    player->m_playerSpeed = 1.1f;
    player->m_speedMultiplier = 5.87;
    return true;
  case 203:
    player->m_playerSpeed = 1.3f;
    player->m_speedMultiplier = 6.0;
    return true;
  case 1334:
    player->m_playerSpeed = 1.6f;
    player->m_speedMultiplier = 6.0;
    return true;
  default:
    return false;
  }
}

void collisionCheckObjects(GJBaseGameLayer *pl, PlayerObject *player,
                           std::vector<GameObject *> *objects, int objectCount,
                           float dt, bool enableSolids) {
  if (objectCount <= 0)
    return;

  CCRect playerRect = player->getObjectRect();

  [[maybe_unused]] float playerMinX = player->getObjectRect().getMinX();
  [[maybe_unused]] float playerMaxX = player->getObjectRect().getMaxX();
  [[maybe_unused]] float playerMinY = player->getObjectRect().getMinY();
  [[maybe_unused]] float playerMaxY = player->getObjectRect().getMaxY();

  for (int i = 0; i < objectCount; i++) {
    GameObject *object = objects->at(i);

    if (!object)
      continue;

    if (object->m_objectType == GameObjectType::Decoration ||
        object->m_objectType == GameObjectType::CollisionObject ||
        object->m_objectType == GameObjectType::SecretCoin ||
        object->m_objectType == GameObjectType::UserCoin ||
        object->m_objectType == GameObjectType::Collectible ||
        object->m_objectType == GameObjectType::EnterEffectObject ||
        object->m_objectID == 286 || object->m_objectID == 287 ||
        object->m_isGroupDisabled || object->m_isDisabled)
      continue;

    if (object->m_objectType == GameObjectType::Solid ||
        object->m_objectType == GameObjectType::Breakable) {
      if (Bot::get()->trajectory().isFakePlayer(player) && !enableSolids) {
        continue;
      }

      if (pl->m_solidCollisionObjectsCount < pl->m_solidCollisionObjectsIndex) {
        pl->m_solidCollisionObjects.at(pl->m_solidCollisionObjectsCount) =
            object;
        pl->m_solidCollisionObjectsCount++;
      } else {
        pl->m_solidCollisionObjects.push_back(object);
        pl->m_solidCollisionObjectsCount++;
        pl->m_solidCollisionObjectsIndex++;
      }

      continue;
    }

    if (object == pl->m_anticheatSpike)
      continue;

    if (object->m_objectType == GameObjectType::Hazard ||
        object->m_objectType == GameObjectType::AnimatedHazard) {
      if (Bot::get()->trajectory().isFakePlayer(player)) {
        continue;
      }
      if (pl->m_hazardCollisionObjectsCount <
          pl->m_hazardCollisionObjectsIndex) {
        pl->m_hazardCollisionObjects.at(pl->m_hazardCollisionObjectsCount) =
            object;
        pl->m_hazardCollisionObjectsCount++;
      } else {
        pl->m_hazardCollisionObjects.push_back(object);
        pl->m_hazardCollisionObjectsCount++;
        pl->m_hazardCollisionObjectsIndex++;
      }

      continue;
    }

    auto bot = Bot::get();
    EffectGameObject *obj = (EffectGameObject *)object;
    if (!obj)
      continue;

    if ((bot->trajectory().playerHasActivated(player, obj) ||
         bot->trajectory().realPlayerHasActivated(player, obj)) &&
        (object->m_objectType != GameObjectType::Slope))
      continue;

    cocos2d::CCRect rect;
    if (object->m_objectType == GameObjectType::Slope) {
      rect = object->getObjectRect(2.0, 2.0);
    } else {
      rect = object->getObjectRect();
    }

    if (object->m_objectRadius <= 0.0) {
      if (!playerRect.intersectsRect(rect))
        continue;
    } else if (!pl->playerCircleCollision(player, object)) {
      continue;
    }

    bool overlaps = true;

    if (object->m_shouldUseOuterOb &&
        (!pl->m_levelSettings->m_fixRadiusCollision ||
         object->m_objectRadius <= 0.0)) {
      OBB2D *box = object->getOrientedBox();
      player->updateOrientedBox();
      OBB2D *playerBox = ((GameObject *)(player))->getOrientedBox();
      overlaps = box->overlaps1Way(playerBox);
    }

    if (object->m_objectType == GameObjectType::Slope) {
      rect = object->getObjectRect();
    }

    if (!overlaps)
      continue;

    switch (object->m_objectType) {
    case GameObjectType::InverseGravityPortal:
      player->m_lastPortalPos = object->getPosition();
      player->m_lastActivatedPortal = object;
      activateForTrajectory(obj, player);
      phys::flipGravity(player, true);
      playerMinX = player->getObjectRect().getMinX();
      playerMaxX = player->getObjectRect().getMaxX();
      playerMinY = player->getObjectRect().getMinY();
      playerMaxY = player->getObjectRect().getMaxY();
      break;
    case GameObjectType::NormalGravityPortal:
      player->m_lastPortalPos = object->getPosition();
      player->m_lastActivatedPortal = object;
      activateForTrajectory(obj, player);
      phys::flipGravity(player, false);
      playerMinX = player->getObjectRect().getMinX();
      playerMaxX = player->getObjectRect().getMaxX();
      playerMinY = player->getObjectRect().getMinY();
      playerMaxY = player->getObjectRect().getMaxY();
      break;
    case GameObjectType::GravityTogglePortal:
      player->m_lastPortalPos = object->getPosition();
      player->m_lastActivatedPortal = object;
      activateForTrajectory(obj, player);
      phys::flipGravity(player, !player->m_isUpsideDown);
      break;
    case GameObjectType::TeleportPortal:
      if (pl->canBeActivatedByPlayer(player, (EffectGameObject *)object)) {
        phys::teleportPlayer(pl, (TeleportPortalObject *)object, player);
        activateForTrajectory(obj, player);
      }
      break;
    case GameObjectType::Slope:
      if (!player->m_isSideways) {
        player->collidedWithSlopeInternal(dt, object, false);
      } else {
        cocos2d::CCRect emptyRect = cocos2d::CCRect{0.0, 0.0, 0.0, 0.0};

        player->handleRotatedCollisionInternal(dt, object, emptyRect, false,
                                               false, true);
      }

      playerMinX = player->getObjectRect().getMinX();
      playerMaxX = player->getObjectRect().getMaxX();
      playerMinY = player->getObjectRect().getMinY();
      playerMaxY = player->getObjectRect().getMaxY();

      break;
    case GameObjectType::CustomRing:
    case GameObjectType::DashRing:
    case GameObjectType::DropRing:
    case GameObjectType::GravityDashRing:
    case GameObjectType::GravityRing:
    case GameObjectType::GreenRing:
    case GameObjectType::PinkJumpRing:
    case GameObjectType::RedJumpRing:
    case GameObjectType::SpiderOrb:
    case GameObjectType::YellowJumpRing:
    case GameObjectType::TeleportOrb:
      if (!player->m_touchingRings->containsObject(object)) {
        player->m_touchingRings->addObject(object);
      }
      player->m_touchedRings.insert(object->m_uniqueID);

      if (!player->m_isShip && !player->m_isBird && !player->m_isDart &&
          !player->m_isSwing && !((RingObject *)object)->m_isSpawnOnly) {
        phys::ringJump(player, (RingObject *)object);
        // Only a ring that was really used is spent. One that is merely
        // touched must stay available for a click later in this prediction.
        if (player->m_usedRings.count(object->m_uniqueID)) {
          activateForTrajectory(obj, player);
        }
      }
      break;
    case GameObjectType::YellowJumpPad:
    case GameObjectType::PinkJumpPad:
    case GameObjectType::RedJumpPad:
    case GameObjectType::SpiderPad:
      phys::bumpPlayerFromGJBGL(pl, player, obj);
      break;
    case GameObjectType::GravityPad: {
      bool isFacingDown = false;
      if (player->m_isSideways) {
        isFacingDown = object->isFacingLeft();
      } else {
        isFacingDown = object->isFacingDown();
      }

      bool canBeActivated = pl->canBeActivatedByPlayer(player, obj);
      if (player->m_isUpsideDown == isFacingDown && canBeActivated) {
        if (obj->m_isReverse) {
          player->reversePlayer(obj);
        }

        player->m_lastPortalPos = obj->getPosition();
        player->m_lastActivatedPortal = obj;
        activateForTrajectory(obj, player);

        phys::propellPlayer(player, 0.8, false, 10);
        phys::flipGravity(player, !isFacingDown);
        player->m_ringJumpedSincePress = true;
      }
      break;
    }
    case GameObjectType::MiniSizePortal:
      if (pl->canBeActivatedByPlayer(player, obj)) {
        player->m_lastPortalPos = obj->getPosition();
        player->m_lastActivatedPortal = obj;
        activateForTrajectory(obj, player);

        phys::togglePlayerScale(player, true);
      }
      break;
    case GameObjectType::RegularSizePortal:
      if (pl->canBeActivatedByPlayer(player, obj)) {
        player->m_lastPortalPos = obj->getPosition();
        player->m_lastActivatedPortal = obj;
        activateForTrajectory(obj, player);

        phys::togglePlayerScale(player, false);
      }
      break;
    case GameObjectType::Special:
      if (object->m_objectID == 0x743) {
        player->m_stateHitHead = 2;
      } else if (object->m_objectID == 0x6db) {
        player->m_stateDartSlide = 2;
      } else if (object->m_objectID == 0x715) {
        player->m_stateNoAutoJump = 2;
      } else if (object->m_objectID == 0x725 && player->m_isDashing) {
        phys::stopDashing(player);
        player->m_jumpBuffered = false;
      } else if (object->m_objectID == 0xb32) {
        player->m_stateFlipGravity = 2;
      } else if (object->m_objectID == 2069 || object->m_objectID == 3645) {
        player->m_stateForce = 2;
        ForceBlockGameObject *forceBlock = (ForceBlockGameObject *)object;
        int forceID = forceBlock->m_forceID;
        if (forceID > 0) {
          if (player->m_touchedForceIds.count(forceID)) {
            if (player->m_touchedForceIds.at(forceID)) {
              break;
            }
          }
          player->m_touchedForceIds.insert({forceID, true});
        }

        // void* fnPtr = reinterpret_cast<void*>(geode::base::get()
        // + 0x4a9370); CCPoint force =
        // (reinterpret_cast<CCPoint(*)(ForceBlockGameObject*,
        // CCPoint)>(fnPtr))(forceBlock, player->getPosition());
        CCPoint force = forceBlock->calculateForceToTarget(player);
        player->m_stateForceVector += force;
      }
      break;
    case GameObjectType::CubePortal:
    case GameObjectType::ShipPortal:
    case GameObjectType::BallPortal:
    case GameObjectType::UfoPortal:
    case GameObjectType::WavePortal:
    case GameObjectType::SpiderPortal:
    case GameObjectType::SwingPortal:
    case GameObjectType::RobotPortal:
      activatingPortal(pl, player, obj);
      break;
    case GameObjectType::EnterEffectObject:
    case GameObjectType::Modifier:
      obj->activatedByPlayer(player);

      if (Bot::get()->trajectory().isFakePlayer(player) &&
          applySpeedPortal(player, obj->m_objectID)) {
        break;
      }

      if (obj->m_isTouchTriggered) {
        // Bot::get()->trajectory().scheduleAction(
        //     [player, pl, obj]() {
        phys::triggerObject(obj, pl, player);
        // }, 1);
      }
      break;
    default:
      break;
    }
  }
}

void triggerObject(EffectGameObject *object, GJBaseGameLayer *pl,
                   PlayerObject *player) {
  auto bot = Bot::get();
  bool isFake = (bot->trajectory().unsafeInner()->m_fakePlayer1 == player ||
                 bot->trajectory().unsafeInner()->m_fakePlayer2 == player);

  switch (object->m_objectID) {
  case 200:
    if (!isFake)
      *(float *)(&pl->m_gameState.m_timeModRelated) = 0.7;
    break;
  case 201:
    if (!isFake)
      *(float *)(&pl->m_gameState.m_timeModRelated) = 0.9;
    break;
  case 202:
    if (!isFake)
      *(float *)(&pl->m_gameState.m_timeModRelated) = 1.1;
    break;
  case 203:
    if (!isFake)
      *(float *)(&pl->m_gameState.m_timeModRelated) = 1.3;
    break;
  case 1334:
    if (!isFake)
      *(float *)(&pl->m_gameState.m_timeModRelated) = 1.6;
    break;
  case 2066: {
    if (object->m_followCPP) {
      break;
    }

    bool isP2 = bot->trajectory().unsafeInner()->m_fakePlayer2 == player;
    if (!object->m_targetPlayer2 && !isP2) {
      player->m_gravityMod = object->m_gravityValue;
    }
    if (object->m_targetPlayer2 && isP2) {
      player->m_gravityMod = object->m_gravityValue;
    }
    break;
  }
  case 2900: {
    RotateGameplayGameObject *rotateObj = (RotateGameplayGameObject *)object;
    player->rotateGameplay(
        rotateObj->m_moveDirection, rotateObj->m_groundDirection,
        rotateObj->m_editVelocity, rotateObj->m_velocityModX,
        rotateObj->m_velocityModY, rotateObj->m_overrideVelocity,
        rotateObj->m_dontSlide);
    break;
  }
  case 3022: {
    phys::teleportPlayer(pl, (TeleportPortalObject *)object, player);
    break;
  }
  // case 901: {
  //     // geode::log::info("Triggering move command for object ID 901");
  //     pl->triggerMoveCommand(object);
  //     break;
  // }
  default: {
    break;
  }
  }

  phys::activateForTrajectory(object, player);
}

void checkSpawnObjects(GJBaseGameLayer *pl, PlayerObject *player) {
  CCPoint position = player->getPosition();

  cocos2d::CCArray *objects =
      (cocos2d::CCArray *)pl->m_spawnObjects->objectForKey(
          pl->m_gameState.m_currentChannel);
  if (!objects) {
    return;
  }

  const int channel = pl->m_gameState.m_currentChannel;
  const auto &related0 = pl->m_gameState.m_spawnChannelRelated0;
  const auto &related1 = pl->m_gameState.m_spawnChannelRelated1;
  auto startIt = related0.find(channel);
  auto backIt = related1.find(channel);
  int startingIndex = startIt == related0.end() ? 0 : startIt->second;
  bool goingBack = backIt != related1.end() && backIt->second;

  for (int i = startingIndex; static_cast<unsigned int>(i) < objects->count();
       i++) {
    SpawnTriggerGameObject *object =
        (SpawnTriggerGameObject *)objects->objectAtIndex(i);
    if (object->m_objectID != 2066 && object->m_objectID != 2900 &&
        object->m_objectID != 3022 && object->m_objectID != 901) {
      continue;
    }

    CCPoint objectPos = object->m_speedStart;

    if (player->m_isSideways) {
      if (goingBack) {
        if (objectPos.y < position.y)
          break;
      } else {
        if (objectPos.y > position.y)
          break;
      }
    } else {
      if (goingBack) {
        if (objectPos.x < position.x)
          break;
      } else {
        if (objectPos.x > position.x)
          break;
      }
    }

    if (object->m_isGroupDisabled)
      continue;
    auto bot = Bot::get();
    if (bot->trajectory().playerHasActivated(player, object) ||
        bot->trajectory().realPlayerHasActivated(player, object))
      continue;

    if (!object->m_isTouchTriggered) {
      phys::triggerObject(object, pl, player);
    }
  }
}
} // namespace phys
