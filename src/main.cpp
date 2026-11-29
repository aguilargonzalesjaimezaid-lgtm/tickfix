// Tickfix: late-input correction for Geometry Dash (Geode).
//
// Idea: every tick the real player's state is saved in a short history. When a
// press/release arrives, a hidden "ghost" player is used to test whether that
// input would have survived if it had happened 0, 1, 2 ... N ticks earlier.
// The smallest N that survives wins: the real player is moved to the state the
// ghost reached "now" and the click goes through.
//
// The ghost technique (detached PlayerObject, filtered collisions, suppressed
// side effects) is adapted from Afterflow by prsevend, MIT licensed.

#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/HardStreak.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <algorithm>
#include <chrono>
#include <deque>

using namespace geode::prelude;

namespace {

    constexpr uint64_t bit(GameObjectType type) {
        return 1ull << static_cast<int>(type);
    }

    // Objects the ghost is allowed to collide with.
    constexpr uint64_t SOLID_MASK = bit(GameObjectType::Solid) | bit(GameObjectType::Hazard) | bit(GameObjectType::Slope) |
                                    bit(GameObjectType::CollisionObject) | bit(GameObjectType::AnimatedHazard);

    // Objects the ghost does NOT simulate. If it gets near one, the result is "unknown"
    // and Tickfix leaves the click alone instead of guessing.
    constexpr uint64_t SPECIAL_MASK =
        bit(GameObjectType::YellowJumpPad) | bit(GameObjectType::PinkJumpPad) | bit(GameObjectType::RedJumpPad) |
        bit(GameObjectType::GravityPad) | bit(GameObjectType::SpiderPad) | bit(GameObjectType::YellowJumpRing) |
        bit(GameObjectType::PinkJumpRing) | bit(GameObjectType::RedJumpRing) | bit(GameObjectType::GravityRing) |
        bit(GameObjectType::GreenRing) | bit(GameObjectType::DropRing) | bit(GameObjectType::CustomRing) |
        bit(GameObjectType::DashRing) | bit(GameObjectType::GravityDashRing) | bit(GameObjectType::SpiderOrb) |
        bit(GameObjectType::InverseGravityPortal) | bit(GameObjectType::NormalGravityPortal) |
        bit(GameObjectType::GravityTogglePortal) | bit(GameObjectType::ShipPortal) | bit(GameObjectType::CubePortal) |
        bit(GameObjectType::BallPortal) | bit(GameObjectType::UfoPortal) | bit(GameObjectType::WavePortal) |
        bit(GameObjectType::RobotPortal) | bit(GameObjectType::SpiderPortal) | bit(GameObjectType::SwingPortal) |
        bit(GameObjectType::DualPortal) | bit(GameObjectType::SoloPortal) | bit(GameObjectType::TeleportPortal) |
        bit(GameObjectType::TeleportOrb) | bit(GameObjectType::RegularSizePortal) | bit(GameObjectType::MiniSizePortal);

    // Player fields that make up the physics state (all used by Afterflow's state mirror).
#define TF_FIELDS(X) \
    X(m_isShip) X(m_isBird) X(m_isBall) X(m_isDart) X(m_isRobot) X(m_isSpider) X(m_isSwing) \
    X(m_isGoingLeft) X(m_isSideways) X(m_isOnGround) X(m_isUpsideDown) X(m_isDashing) \
    X(m_vehicleSize) X(m_playerSpeed) X(m_gravityMod) X(m_gravity) X(m_speedMultiplier) \
    X(m_yVelocity) X(m_fallSpeed) X(m_yVelocityBeforeSlope) X(m_groundYVelocity) X(m_accelerationOrSpeed) \
    X(m_isAccelerating) X(m_maybeIsFalling) X(m_isOnGround2) X(m_isOnGround3) X(m_isOnGround4) X(m_stateOnGround) \
    X(m_totalTime) X(m_lastLandTime) X(m_lastJumpTime) X(m_lastFlipTime) \
    X(m_lastPosition) X(m_lastGroundedPos) \
    X(m_holdingButtons) X(m_jumpBuffered) X(m_wasJumpBuffered) X(m_stateJumpBuffered) \
    X(m_stateRingJump) X(m_stateRingJump2) X(m_wasRobotJump) X(m_touchedRing) X(m_touchedPad) X(m_touchedGravityPortal) \
    X(m_isOnSlope) X(m_wasOnSlope) X(m_slopeVelocity) X(m_isCollidingWithSlope) X(m_currentSlopeYVelocity) \
    X(m_stateHitHead) X(m_stateFlipGravity) X(m_stateNoAutoJump) X(m_stateNoStickX) X(m_stateNoStickY) \
    X(m_snapDistance) X(m_collidedTopMinY) X(m_collidedBottomMaxY) X(m_collidedLeftMaxX) X(m_collidedRightMinX) \
    X(m_lastGroundObject) X(m_preLastGroundObject) X(m_maybeLastGroundObject) X(m_collidedObject) X(m_objectSnappedTo) \
    X(m_dashX) X(m_dashY) X(m_dashAngle) X(m_dashStartTime)

    struct Snap {
        CCPoint position{};
        float rotation = 0.f;
#define X(field) decltype(PlayerObject::field) field{};
        TF_FIELDS(X)
#undef X
    };

    Snap capture(PlayerObject* player) {
        Snap snap;
        snap.position = player->getPosition();
        snap.rotation = player->getRotation();
#define X(field) snap.field = player->field;
        TF_FIELDS(X)
#undef X
        return snap;
    }

    void restore(PlayerObject* player, Snap const& snap) {
        player->setPosition(snap.position);
        player->m_position = snap.position;
        player->setRotation(snap.rotation);
#define X(field) player->field = snap.field;
        TF_FIELDS(X)
#undef X
    }

    struct Tick {
        Snap snap;
        float dt = 0.25f;
    };

    struct State {
        std::deque<Tick> history;
        PlayerObject* ghost = nullptr;
        CCLayer* ghostLayer = nullptr;
        bool simulating = false;
        bool ghostDied = false;
        bool sawSpecial = false;
        long long budget = 0;
    } S;

    bool enabled() {
        return Mod::get()->getSettingValue<bool>("enabled");
    }
    int maxRewind() {
        return static_cast<int>(Mod::get()->getSettingValue<int64_t>("max-rewind-ticks"));
    }
    int horizonTicks() {
        return static_cast<int>(Mod::get()->getSettingValue<int64_t>("horizon-ticks"));
    }
    int holdTicks() {
        return static_cast<int>(Mod::get()->getSettingValue<int64_t>("hold-ticks"));
    }
    bool logging() {
        return Mod::get()->getSettingValue<bool>("log");
    }

    bool isGhost(PlayerObject* player) {
        return player && player == S.ghost;
    }

    void retireGhost() {
        if (S.ghost) {
            S.ghost->removeFromParentAndCleanup(true);
            S.ghost->release();
            S.ghost = nullptr;
        }
        if (S.ghostLayer) {
            S.ghostLayer->removeAllChildrenWithCleanup(true);
            S.ghostLayer->release();
            S.ghostLayer = nullptr;
        }
        S.simulating = false;
        S.history.clear();
    }

    void createGhost(PlayLayer* layer) {
        retireGhost();
        S.ghostLayer = CCLayer::create();
        if (!S.ghostLayer) {
            return;
        }
        S.ghostLayer->retain();
        auto* ghost = PlayerObject::create(1, 1, layer, S.ghostLayer, true);
        if (!ghost) {
            retireGhost();
            return;
        }
        ghost->retain();
        ghost->setPosition(CCPoint(0.f, 105.f));
        ghost->setVisible(false);
        ghost->m_playEffects = false;
        ghost->unscheduleUpdate();
        ghost->stopAllActions();
        S.ghostLayer->addChild(ghost);
        S.ghost = ghost;
    }

    // Cube, ship and wave only: they react to hold/release without one-shot side effects.
    bool supportedMode(PlayerObject* player) {
        return !(player->m_isBird || player->m_isBall || player->m_isRobot || player->m_isSpider || player->m_isSwing);
    }

    bool sameMode(Snap const& snap, PlayerObject* player) {
        return snap.m_isShip == player->m_isShip && snap.m_isDart == player->m_isDart && snap.m_isBird == player->m_isBird &&
               snap.m_isBall == player->m_isBall && snap.m_isRobot == player->m_isRobot && snap.m_isSpider == player->m_isSpider &&
               snap.m_isSwing == player->m_isSwing && snap.m_vehicleSize == player->m_vehicleSize &&
               snap.m_playerSpeed == player->m_playerSpeed;
    }

    void prepareGhost(PlayerObject* real, Snap const& snap) {
        auto* ghost = S.ghost;
        ghost->setVisible(false);
        ghost->resetTouchedRings(true);
        ghost->copyAttributes(real);
        ghost->m_playEffects = false;
        ghost->setScale(real->getScale());
        ghost->setContentSize(real->getContentSize());
        ghost->m_width = real->m_width;
        ghost->m_height = real->m_height;
        ghost->m_lastActivatedPortal = real->m_lastActivatedPortal;
        restore(ghost, snap);
    }

    void ghostPress(bool isDown) {
        if (isDown) {
            S.ghost->pushButton(PlayerButton::Jump);
        }
        else {
            S.ghost->releaseButton(PlayerButton::Jump);
        }
    }

    // One ghost tick. Returns false if the ghost died.
    bool stepGhost(PlayLayer* layer, float dt) {
        auto* ghost = S.ghost;
        ghost->update(dt);
        ghost->updateRotation(dt);
        if (S.ghostDied) {
            return false;
        }
        for (auto* dict : { ghost->m_collisionLogTop, ghost->m_collisionLogBottom, ghost->m_collisionLogLeft, ghost->m_collisionLogRight }) {
            if (dict) {
                dict->removeAllObjects();
            }
        }
        layer->checkCollisions(ghost, dt, false);
        --S.budget;
        return !S.ghostDied;
    }

    enum class Outcome { Survived, Died, Unknown };

    // Starts from `start`, applies the input on the first tick, advances `catchUp` ticks
    // (using the dts that really happened), then `horizon` more ticks.
    // `nowState` receives the ghost state right after the catch-up.
    Outcome simulate(PlayLayer* layer, PlayerObject* real, Snap const& start, bool isDown, size_t firstDtIndex, int catchUp,
        float lastDt, Snap* nowState) {
        S.simulating = true;
        S.ghostDied = false;
        S.sawSpecial = false;
        struct Guard {
            ~Guard() {
                S.simulating = false;
            }
        } guard;

        prepareGhost(real, start);
        ghostPress(isDown);

        bool const releasesAfterHold = isDown && !real->m_isShip && !real->m_isDart;
        int const holdLimit = holdTicks();
        int const horizon = horizonTicks();
        int const total = catchUp + horizon;

        for (int tick = 0; tick < total; ++tick) {
            if (S.budget <= 0) {
                return Outcome::Unknown;
            }
            if (releasesAfterHold && tick == holdLimit) {
                ghostPress(false);
            }
            float dt = tick < catchUp ? S.history[firstDtIndex + tick].dt : lastDt;
            if (!stepGhost(layer, dt)) {
                return Outcome::Died;
            }
            if (S.sawSpecial) {
                return Outcome::Unknown;
            }
            if (tick == catchUp - 1 && nowState) {
                *nowState = capture(S.ghost);
            }
        }
        if (catchUp == 0 && nowState) {
            *nowState = start;
        }
        return Outcome::Survived;
    }

    // Returns how many ticks the input was moved back (0 = leave it alone).
    int correct(PlayLayer* layer, PlayerObject* real, bool isDown) {
        auto& history = S.history;
        if (!S.ghost || history.empty()) {
            return 0;
        }
        auto started = std::chrono::steady_clock::now();
        S.budget = 24000;
        float const lastDt = history.back().dt;

        // Would the click as given already be fine? Then nothing to fix.
        Outcome baseline = simulate(layer, real, capture(real), isDown, 0, 0, lastDt, nullptr);
        if (baseline != Outcome::Died) {
            return 0;
        }

        int const limit = std::min<int>(maxRewind(), static_cast<int>(history.size()));
        for (int back = 1; back <= limit; ++back) {
            size_t index = history.size() - back;
            if (!sameMode(history[index].snap, real)) {
                break;
            }
            auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
            if (elapsed > 12.0 || S.budget <= 0) {
                break;
            }
            Snap nowState;
            Outcome outcome = simulate(layer, real, history[index].snap, isDown, index, back, lastDt, &nowState);
            if (outcome != Outcome::Survived) {
                continue;
            }

            // Move the real player to where the corrected click would have put it.
            auto holding = real->m_holdingButtons;
            restore(real, nowState);
            real->m_holdingButtons = holding;
            history.clear();
            if (logging()) {
                log::info("tickfix: {} moved {} ticks earlier", isDown ? "press" : "release", back);
            }
            return back;
        }
        return 0;
    }

} // namespace

class $modify(TfPlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool useReplayData, bool dontCreateObjects) {
        if (!PlayLayer::init(level, useReplayData, dontCreateObjects)) {
            return false;
        }
        createGhost(this);
        return true;
    }

    void onQuit() {
        retireGhost();
        PlayLayer::onQuit();
    }

    void onExit() {
        retireGhost();
        PlayLayer::onExit();
    }

    void resetLevel() {
        S.history.clear();
        PlayLayer::resetLevel();
    }

    void pauseGame(bool unfocused) {
        S.history.clear();
        PlayLayer::pauseGame(unfocused);
    }

    void resume() {
        S.history.clear();
        PlayLayer::resume();
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (S.simulating || isGhost(player)) {
            if (S.simulating) {
                S.ghostDied = true;
            }
            return;
        }
        S.history.clear();
        PlayLayer::destroyPlayer(player, object);
    }

    void playEndAnimationToPos(CCPoint position) {
        if (S.simulating) {
            return;
        }
        PlayLayer::playEndAnimationToPos(position);
    }

    void spawnCircle() {
        if (S.simulating) {
            return;
        }
        PlayLayer::spawnCircle();
    }
};

class $modify(TfPlayerObject, PlayerObject) {
    void update(float dt) {
        if (!S.simulating && enabled()) {
            auto* layer = PlayLayer::get();
            if (layer && this == layer->m_player1 && !layer->m_isPaused && !m_isDead) {
                S.history.push_back({ capture(this), dt });
                size_t cap = static_cast<size_t>(maxRewind()) + 2;
                while (S.history.size() > cap) {
                    S.history.pop_front();
                }
            }
        }
        PlayerObject::update(dt);
    }

    bool simGhost() {
        return S.simulating && isGhost(this);
    }

    void incrementJumps() {
        if (S.simulating) {
            return;
        }
        PlayerObject::incrementJumps();
    }

    void playDeathEffect() {
        if (S.simulating || isGhost(this)) {
            return;
        }
        PlayerObject::playDeathEffect();
    }

    void playerDestroyed(bool suppressEffects) {
        if (S.simulating || isGhost(this)) {
            if (S.simulating) {
                S.ghostDied = true;
            }
            return;
        }
        PlayerObject::playerDestroyed(suppressEffects);
    }

    void spawnCircle() {
        if (!simGhost()) {
            PlayerObject::spawnCircle();
        }
    }

    void playBumpEffect(int type, GameObject* object) {
        if (!simGhost()) {
            PlayerObject::playBumpEffect(type, object);
        }
    }

    void activateStreak() {
        if (!simGhost()) {
            PlayerObject::activateStreak();
        }
    }

    void toggleGhostEffect(GhostType type) {
        if (!simGhost()) {
            PlayerObject::toggleGhostEffect(type);
        }
    }
};

class $modify(TfHardStreak, HardStreak) {
    void addPoint(CCPoint point) {
        if (S.simulating) {
            return;
        }
        HardStreak::addPoint(point);
    }
};

class $modify(TfBaseGameLayer, GJBaseGameLayer) {
    void handleButton(bool isDown, int button, bool isPlayer1) {
        auto* layer = PlayLayer::get();
        bool candidate = enabled() && !S.simulating && button == 1 && layer && static_cast<GJBaseGameLayer*>(layer) == this &&
                         !layer->m_isPaused && !layer->m_isPlatformer && !layer->m_gameState.m_isDualMode &&
                         !(layer->m_level && layer->m_level->m_twoPlayerMode);
        if (candidate) {
            auto* real = this->m_player1;
            if (real && !real->m_isDead && supportedMode(real)) {
                correct(layer, real, isDown);
            }
        }
        GJBaseGameLayer::handleButton(isDown, button, isPlayer1);
    }

    // While the ghost runs it only collides with solids and hazards; anything else
    // that is close marks the result as "unknown".
    void collisionCheckObjects(PlayerObject* player, gd::vector<GameObject*>* objects, int count, float dt) {
        if (!S.simulating) {
            GJBaseGameLayer::collisionCheckObjects(player, objects, count, dt);
            return;
        }
        static gd::vector<GameObject*> kept;
        kept.clear();
        bool haveRect = false;
        CCRect ghostRect;
        for (int i = 0; i < count; ++i) {
            auto* object = (*objects)[i];
            if (!object) {
                continue;
            }
            auto type = static_cast<unsigned>(object->m_objectType);
            uint64_t mask = type < 64 ? (1ull << type) : 0;
            if (mask & SOLID_MASK) {
                kept.push_back(object);
                continue;
            }
            if (mask & SPECIAL_MASK) {
                if (!haveRect) {
                    ghostRect = player->getObjectRect();
                    haveRect = true;
                }
                if (ghostRect.intersectsRect(object->getObjectRect())) {
                    S.sawSpecial = true;
                }
            }
        }
        GJBaseGameLayer::collisionCheckObjects(player, &kept, static_cast<int>(kept.size()), dt);
    }

    bool canBeActivatedByPlayer(PlayerObject* player, EffectGameObject* object) {
        if (S.simulating) {
            return false;
        }
        return GJBaseGameLayer::canBeActivatedByPlayer(player, object);
    }

    void playerTouchedRing(PlayerObject* player, RingObject* ring) {
        if (S.simulating) {
            S.sawSpecial = true;
            return;
        }
        GJBaseGameLayer::playerTouchedRing(player, ring);
    }

    void playerTouchedTrigger(PlayerObject* player, EffectGameObject* object) {
        if (S.simulating) {
            return;
        }
        GJBaseGameLayer::playerTouchedTrigger(player, object);
    }

    void playerWillSwitchMode(PlayerObject* player, GameObject* object) {
        if (S.simulating) {
            S.sawSpecial = true;
            return;
        }
        GJBaseGameLayer::playerWillSwitchMode(player, object);
    }

    void flipGravity(PlayerObject* player, bool flip, bool suppressEffects) {
        if (S.simulating) {
            S.sawSpecial = true;
            return;
        }
        GJBaseGameLayer::flipGravity(player, flip, suppressEffects);
    }

    void gameEventTriggered(GJGameEvent gameEvent, int materialId, int playerId) {
        if (S.simulating) {
            return;
        }
        GJBaseGameLayer::gameEventTriggered(gameEvent, materialId, playerId);
    }

    void toggleGroupTriggered(int groupId, bool activate, gd::vector<int> const& remap, int triggerId, int controlId) {
        if (S.simulating) {
            return;
        }
        GJBaseGameLayer::toggleGroupTriggered(groupId, activate, remap, triggerId, controlId);
    }

    void spawnGroup(int groupId, bool ordered, double delay, gd::vector<int> const& remap, int triggerId, int controlId) {
        if (S.simulating) {
            return;
        }
        GJBaseGameLayer::spawnGroup(groupId, ordered, delay, remap, triggerId, controlId);
    }

    void toggleGroup(int groupId, bool activate) {
        if (S.simulating) {
            return;
        }
        GJBaseGameLayer::toggleGroup(groupId, activate);
    }

    void pickupItem(EffectGameObject* object) {
        if (S.simulating) {
            return;
        }
        GJBaseGameLayer::pickupItem(object);
    }

    void updateCounters(int counterId, int value) {
        if (S.simulating) {
            return;
        }
        GJBaseGameLayer::updateCounters(counterId, value);
    }

    void activateItemEditTrigger(ItemTriggerGameObject* trigger) {
        if (S.simulating) {
            return;
        }
        GJBaseGameLayer::activateItemEditTrigger(trigger);
    }

    void activateItemCompareTrigger(ItemTriggerGameObject* trigger, gd::vector<int> const& remap) {
        if (S.simulating) {
            return;
        }
        GJBaseGameLayer::activateItemCompareTrigger(trigger, remap);
    }
};
