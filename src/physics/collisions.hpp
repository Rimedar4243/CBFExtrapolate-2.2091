#pragma once

#include <Geode/Geode.hpp>

#include "bot/bot.hpp"
#include "gravity.hpp"
#include "object.hpp"
#include "trajectory/trajectory.hpp"

namespace phys {

void activateForTrajectory(EffectGameObject *obj, PlayerObject *player);

// is the player in the game mode this portal leads to?
inline bool isInPortalMode(PlayerObject *player, GameObjectType portal) {
  switch (portal) {
  case GameObjectType::ShipPortal:
    return player->m_isShip;
  case GameObjectType::BallPortal:
    return player->m_isBall;
  case GameObjectType::UfoPortal:
    return player->m_isBird;
  case GameObjectType::WavePortal:
    return player->m_isDart;
  case GameObjectType::SpiderPortal:
    return player->m_isSpider;
  case GameObjectType::SwingPortal:
    return player->m_isSwing;
  case GameObjectType::RobotPortal:
    return player->m_isRobot;
  case GameObjectType::CubePortal:
    return !player->m_isShip && !player->m_isBall && !player->m_isBird &&
           !player->m_isDart && !player->m_isSpider && !player->m_isSwing &&
           !player->m_isRobot;
  default:
    return false;
  }
}

inline bool activatingPortal(GJBaseGameLayer *pl, PlayerObject *player,
                             EffectGameObject *portal) {
  if (pl->canBeActivatedByPlayer(player, portal)) {
    if (Bot::get()->trajectory().playerHasActivated(player, portal)) {
      return false;
    }

    if (!Bot::get()->trajectory().isFakePlayer(player)) {
      pl->playerWillSwitchMode(player, portal);
    } else if (pl->m_gameState.m_isDualMode &&
               !pl->m_gameState.m_unlinkDualGravity && pl->m_levelSettings &&
               !pl->m_levelSettings->m_twoPlayerMode) {
      // dual mode with linked gravity: a player that follows the other one
      // into its game mode gets the opposite gravity
      auto other = Bot::get()->trajectory().getOtherPlayer(player);
      if (other && isInPortalMode(other, portal->m_objectType)) {
        flipGravityInner(player, !other->m_isUpsideDown);
      }
    }

    bool isTheSame =
        ((portal->m_objectType == GameObjectType::ShipPortal) &&
         player->m_isShip) ||
        ((portal->m_objectType == GameObjectType::BallPortal) &&
         player->m_isBall) ||
        ((portal->m_objectType == GameObjectType::UfoPortal) &&
         player->m_isBird) ||
        ((portal->m_objectType == GameObjectType::WavePortal) &&
         player->m_isDart) ||
        ((portal->m_objectType == GameObjectType::SpiderPortal) &&
         player->m_isSpider) ||
        ((portal->m_objectType == GameObjectType::SwingPortal) &&
         player->m_isSwing) ||
        ((portal->m_objectType == GameObjectType::RobotPortal) &&
         player->m_isRobot) ||
        ((portal->m_objectType == GameObjectType::CubePortal) &&
         (!(player->m_isShip || player->m_isBall || player->m_isBird ||
            player->m_isDart || player->m_isSpider || player->m_isSwing)));

    cocos2d::CCPoint position = player->getPosition();
    // if (portal->m_objectType == GameObjectType::CubePortal) {
    player->switchedToMode(portal->m_objectType);
    // }

    switch (portal->m_objectType) {
    case GameObjectType::ShipPortal:
      player->toggleFlyMode(true, true);
      break;
    case GameObjectType::BallPortal:
      player->toggleRollMode(true, true);
      break;
    case GameObjectType::UfoPortal:
      player->toggleBirdMode(true, true);
      break;
    case GameObjectType::WavePortal:
      player->toggleDartMode(true, true);
      break;
    case GameObjectType::SpiderPortal:
      player->toggleSpiderMode(true, true);
      break;
    case GameObjectType::SwingPortal:
      player->toggleSwingMode(true, true);
      break;
    case GameObjectType::RobotPortal:
      player->toggleRobotMode(true, true);
      break;
    default:
      break;
    }

    player->setPosition(position);
    player->m_iconSprite->setPosition(position);
    player->m_vehicleSprite->setPosition(position);

    player->m_lastPortalPos = portal->getPosition();
    player->m_lastActivatedPortal = portal;
    activateForTrajectory(portal, player);

    return !isTheSame;
  }

  return false;
}

void bumpPlayerFromGJBGL(GJBaseGameLayer *pl, PlayerObject *player,
                         EffectGameObject *object);

void collisionCheckObjects(GJBaseGameLayer *pl, PlayerObject *player,
                           std::vector<GameObject *> *objects, int objectCount,
                           float dt, bool enableSolids = true);

// the speed a predicted step got from a speed portal, 0 for none
inline float speedChange = 0.f;
void applySpeed(PlayerObject *player, float speed);

void triggerObject(EffectGameObject *obj, GJBaseGameLayer *pl,
                   PlayerObject *player);
void checkSpawnObjects(GJBaseGameLayer *pl, PlayerObject *player);
} // namespace phys
