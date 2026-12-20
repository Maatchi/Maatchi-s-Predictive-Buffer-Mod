/**
 * Maatchi's Predictive Buffer
 *
 * Trajectory-based input buffer. When the player presses (or, for wave / robot,
 * releases), a hidden "ghost" copy of the player is simulated a short way into the
 * future. If doing the input right now would get the ghost killed, but doing it a
 * few physics ticks later would not, the real input is held back for exactly that
 * long and then replayed.
 *
 * 1 frame @ 60 FPS == 4 physics ticks (GD steps physics at 240 Hz).
 *
 * This source was recreated from the behaviour of the Windows-only
 * "Predictive Input Buffer" binary by lilWC. The platform-specific bits (F6 hotkey,
 * Windows debug console) were replaced by Geode settings so it works on Android.
 */
#include <Geode/Geode.hpp>
#include <Geode/modify/EffectGameObject.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/GameObject.hpp>
#include <Geode/modify/HardStreak.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>

#include <algorithm>

using namespace geode::prelude;

// GD 2.2091+ (Geode 6) uses std::vector in its bindings, older versions used gd::vector.
#if GEODE_COMP_GD_VERSION >= 22090
template <class T>
using GDVec = std::vector<T>;
#else
template <class T>
using GDVec = gd::vector<T>;
#endif

namespace pb {

    constexpr int TICKS_PER_FRAME = 4;

    struct State {
        bool simulating = false;   // a ghost simulation is running
        bool inject = false;       // we are replaying an input ourselves
        bool hit = false;          // ghost died during the simulation
        bool rawDown = false;      // what the player's finger is really doing
        bool lastSent = false;     // last state actually delivered to the game
        bool rawIsP1 = true;       // which side the raw input came from
        int delayLeft = -1;        // >=0: ticks until pending input fires, -1 idle, -2 send opposite next tick
        bool pendDown = false;     // state of the pending (delayed) input
        bool pendChange = false;   // input changed while one was pending
        float stepDt = 0.25f;      // dt of one physics tick, as seen by PlayerObject::update
        int sinceInput = 999;      // ticks since the last input event
        int rapid = 0;             // consecutive quick inputs (spam detector)
        PlayerObject* ghost1 = nullptr;
        PlayerObject* ghost2 = nullptr;
    };

    inline State g;

    // ---- settings -------------------------------------------------------------------

    inline bool enabled() {
        return Mod::get()->getSettingValue<bool>("enabled");
    }

    inline int framesToTicks(char const* key) {
        auto frames = static_cast<int>(Mod::get()->getSettingValue<int64_t>(key));
        return std::clamp(frames, 1, 10) * TICKS_PER_FRAME;
    }

    // ---- state helpers --------------------------------------------------------------

    inline void resetRuntime() {
        g.simulating = false;
        g.inject = false;
        g.hit = false;
        g.rawDown = false;
        g.lastSent = false;
        g.rawIsP1 = true;
        g.delayLeft = -1;
        g.pendDown = false;
        g.pendChange = false;
        g.sinceInput = 999;
        g.rapid = 0;
    }

    inline void releaseGhosts() {
        // The ghosts are children of the object layer (which holds its own reference),
        // we only drop the extra reference we took when creating them.
        if (g.ghost1) {
            g.ghost1->release();
            g.ghost1 = nullptr;
        }
        if (g.ghost2) {
            g.ghost2->release();
            g.ghost2 = nullptr;
        }
    }

    inline PlayerObject* makeGhost(GJBaseGameLayer* layer) {
        auto* ghost = PlayerObject::create(1, 1, layer, layer, true);
        if (!ghost) return nullptr;
        ghost->retain();
        ghost->setPosition({0.f, 105.f});
        ghost->setVisible(false);
        if (layer->m_objectLayer) layer->m_objectLayer->addChild(ghost);
        return ghost;
    }

    inline void setupGhosts(GJBaseGameLayer* layer) {
        releaseGhosts();
        resetRuntime();
        g.stepDt = 0.25f;
        g.ghost1 = makeGhost(layer);
        g.ghost2 = makeGhost(layer);
    }

    inline void sendButton(GJBaseGameLayer* layer, bool down, bool isPlayer1) {
        g.inject = true;
        layer->handleButton(down, 1, isPlayer1);
        g.inject = false;
    }

    inline float simDt() {
        // use the real step dt when it looks sane, otherwise assume the normal 240 Hz step
        return (g.stepDt > 0.001f && g.stepDt < 2.0f) ? g.stepDt : 0.25f;
    }

    // ---- ghost simulation -----------------------------------------------------------

    inline void syncGhost(PlayerObject* ghost, PlayerObject* real) {
        ghost->copyAttributes(real);
        ghost->setRotation(real->getRotation());
        ghost->setScale(real->getScale());
        ghost->setPosition(real->getPosition());
        ghost->m_width = real->m_width;
        ghost->m_height = real->m_height;
        ghost->m_isOnGround = real->m_isOnGround;
        ghost->m_isUpsideDown = real->m_isUpsideDown;
        ghost->m_vehicleSize = real->m_vehicleSize;
        ghost->m_playerSpeed = real->m_playerSpeed;
    }

    inline void clearLogs(PlayerObject* p) {
        if (p->m_collisionLogTop) p->m_collisionLogTop->removeAllObjects();
        if (p->m_collisionLogBottom) p->m_collisionLogBottom->removeAllObjects();
        if (p->m_collisionLogLeft) p->m_collisionLogLeft->removeAllObjects();
        if (p->m_collisionLogRight) p->m_collisionLogRight->removeAllObjects();
    }

    inline bool flyingLike(PlayerObject* p) {
        return p->m_isDart || p->m_isBird || p->m_isSwing;
    }

    /**
     * Runs the ghost forward and returns how many ticks (counted from the moment the
     * input is applied) it survived, capped at `horizon`.
     *
     * `delay`  - physics ticks to wait before applying the input.
     * `down`   - true = press, false = release.
     * `diedBeforePress` - set when the ghost died before the input was even applied,
     *                     meaning no amount of delaying can help.
     */
    inline int simulate(
        GJBaseGameLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual,
        int delay, bool down, int horizon, bool& diedBeforePress
    ) {
        diedBeforePress = false;
        auto* a = g.ghost1;
        auto* b = g.ghost2;
        if (!a || !p1) return 0;
        bool const useB = dual && b && p2;

        g.simulating = true;
        g.hit = false;

        syncGhost(a, p1);
        if (useB) syncGhost(b, p2);

        // Cube-like modes can stop early once the player has clearly landed again.
        bool keepFull = flyingLike(p1);
        if (!keepFull) {
            keepFull = (dual && p2) ? flyingLike(p2) : false;
        }

        int const total = horizon + delay;
        if (total <= 0) {
            g.simulating = false;
            return 0;
        }

        float const dt = simDt();
        int survived = 0;
        int airTicks = 0;
        int groundTicks = 0;

        for (int i = 0; i < total; ++i) {
            if (i == delay) {
                if (down) {
                    a->pushButton(PlayerButton::Jump);
                    if (useB) b->pushButton(PlayerButton::Jump);
                }
                else {
                    a->releaseButton(PlayerButton::Jump);
                    if (useB) b->releaseButton(PlayerButton::Jump);
                }
            }

            a->update(dt);
            a->updateRotation(dt);
            if (useB) {
                b->update(dt);
                b->updateRotation(dt);
            }

            if (!g.hit) {
                clearLogs(a);
                layer->checkCollisions(a, dt, false);
            }
            if (!g.hit && useB) {
                clearLogs(b);
                layer->checkCollisions(b, dt, false);
            }

            if (g.hit) {
                if (i < delay) diedBeforePress = true;
                g.simulating = false;
                return survived;
            }

            if (i < delay) continue;
            ++survived;
            if (keepFull) continue;

            bool const grounded = a->m_isOnGround && (!useB || b->m_isOnGround);
            if (!grounded) {
                ++airTicks;
                groundTicks = 0;
                continue;
            }
            if (airTicks < 6) continue;
            if (groundTicks > 2) {
                // airborne for a while and then landed safely: good enough
                g.simulating = false;
                return horizon;
            }
            ++groundTicks;
        }

        g.simulating = false;
        return survived;
    }

} // namespace pb

// =====================================================================================
// Hooks
// =====================================================================================

class $modify(PBBaseGameLayer, GJBaseGameLayer) {
    void handleButton(bool down, int button, bool isPlayer1) {
        using namespace pb;

        // Our own replayed inputs, ghost simulation and non-jump buttons go straight through.
        if (g.inject || g.simulating || button != 1) {
            return GJBaseGameLayer::handleButton(down, button, isPlayer1);
        }

        auto* pl = PlayLayer::get();
        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this) {
            return GJBaseGameLayer::handleButton(down, button, isPlayer1);
        }

        auto pass = [&]() {
            g.lastSent = down;
            GJBaseGameLayer::handleButton(down, button, isPlayer1);
        };

        auto* p1 = pl->m_player1;
        auto* p2 = pl->m_player2;
        bool const dual = pl->m_gameState.m_isDualMode && p2;

        // Platformer: leave the second player's input alone.
        if (!isPlayer1 && pl->m_levelSettings && pl->m_levelSettings->m_platformerMode) {
            return GJBaseGameLayer::handleButton(down, button, isPlayer1);
        }

        g.rawIsP1 = isPlayer1;
        g.rawDown = down;

        if (!enabled()) return pass();

        // Nothing to buffer when dead or flying a ship.
        if (!p1 || p1->m_isDead || p1->m_isShip || (dual && p2->m_isShip)) {
            g.delayLeft = -1;
            g.pendChange = false;
            return pass();
        }

        // An input is already waiting: just remember that the finger changed again.
        if (g.delayLeft >= 0) {
            g.pendChange = (g.pendDown != down);
            g.sinceInput = 0;
            return;
        }
        // The delayed press fired last tick and its opposite is still owed: send it now.
        if (g.delayLeft == -2) {
            g.delayLeft = -1;
            g.pendChange = false;
            bool const inverse = !g.pendDown;
            if (g.lastSent != inverse) {
                g.lastSent = inverse;
                sendButton(this, inverse, isPlayer1);
            }
        }

        bool const wave1 = p1->m_isDart;
        bool const wave2 = dual && p2->m_isDart;
        bool const anyWave = wave1 || wave2;

        bool mini = false;
        if (wave1 && p1->m_vehicleSize < 1.f) mini = true;
        else if (wave2 && p2->m_vehicleSize < 1.f) mini = true;

        // Rapid-fire spam in wave is passed through untouched.
        if (g.sinceInput < 8) {
            int const c = g.rapid++;
            g.sinceInput = 0;
            if (c >= 2 && anyWave) return pass();
        }
        else {
            g.sinceInput = 0;
            g.rapid = 0;
        }

        // Decide whether this event is worth buffering at all:
        //  - anything while a wave is active
        //  - presses always
        //  - releases only for robot
        bool buffer = false;
        if (anyWave) {
            buffer = true;
        }
        else if (down) {
            buffer = true;
        }
        else {
            buffer = p1->m_isRobot || (dual && p2->m_isRobot);
        }
        if (!buffer) {
            g.lastSent = false;
            return GJBaseGameLayer::handleButton(down, button, isPlayer1);
        }

        g.pendChange = false;

        int const horizon = mini ? 28 : (anyWave ? 38 : 48);
        int const maxDelay = anyWave ? framesToTicks("wave-buffer-frames") : framesToTicks("buffer-frames");

        bool died = false;
        int const t0 = simulate(this, p1, p2, dual, 0, down, horizon, died);
        if (t0 >= horizon || maxDelay <= 0) return pass();

        int found = 0;
        int result = t0;

        if (!anyWave) {
            int const window = std::min(horizon, t0 + 12);
            for (int k = 1; k <= maxDelay; ++k) {
                result = simulate(this, p1, p2, dual, k, down, horizon, died);
                if (died) return pass();
                if (result >= window) {
                    found = k;
                    break;
                }
            }
        }
        else {
            int threshold = t0 + 10;
            int need = 6;
            for (int k = 1; k <= maxDelay; ++k, threshold += 2, need += 2) {
                result = simulate(this, p1, p2, dual, k, down, horizon, died);
                if (died) return pass();
                bool const ok = result >= threshold || (result >= horizon && result - t0 >= need);
                if (ok) {
                    found = k;
                    break;
                }
            }
        }

        if (found <= 0) return pass();

        if (Mod::get()->getSettingValue<bool>("log-saves")) {
            log::info(
                "SAVED +{} ticks ({:.2f} frames) on {}: {} -> {} ticks survived [limit {}]",
                found, found / static_cast<float>(TICKS_PER_FRAME), down ? "press" : "release",
                t0, result, maxDelay
            );
        }

        // Swallow the real input; PBPlayerObject::update replays it after `found` ticks.
        g.pendDown = down;
        g.delayLeft = found;
    }

    void collisionCheckObjects(PlayerObject* object, GDVec<GameObject*>* objects, int objectCount, float dt) {
        if (!pb::g.simulating || !objects) {
            return GJBaseGameLayer::collisionCheckObjects(object, objects, objectCount, dt);
        }

        // While simulating, only look at objects that can actually kill or block the ghost.
        GDVec<GameObject*> filtered;
        int const n = std::min(objectCount, static_cast<int>(objects->size()));
        filtered.reserve(static_cast<size_t>(std::max(n, 0)));
        for (int i = 0; i < n; ++i) {
            auto* o = (*objects)[i];
            if (!o) continue;
            switch (o->m_objectType) {
                case GameObjectType::Solid:
                case GameObjectType::Hazard:
                case GameObjectType::Slope:
                case GameObjectType::CollisionObject:
                case GameObjectType::AnimatedHazard:
                    filtered.push_back(o);
                    break;
                default:
                    break;
            }
        }
        GJBaseGameLayer::collisionCheckObjects(object, &filtered, static_cast<int>(filtered.size()), dt);
    }

    bool canBeActivatedByPlayer(PlayerObject* player, EffectGameObject* object) {
        if (pb::g.simulating) return false;
        return GJBaseGameLayer::canBeActivatedByPlayer(player, object);
    }

    void playerTouchedRing(PlayerObject* player, RingObject* object) {
        if (pb::g.simulating) return;
        GJBaseGameLayer::playerTouchedRing(player, object);
    }
};

class $modify(PBPlayerObject, PlayerObject) {
    void update(float dt) {
        if (!pb::g.simulating) preUpdate();
        PlayerObject::update(dt);
        if (!pb::g.simulating) {
            if (auto* pl = PlayLayer::get()) {
                float const timeWarp = pl->m_gameState.m_timeWarp;
                pb::g.stepDt = timeWarp > 0.f ? dt / timeWarp : dt;
            }
        }
    }

    // Replays delayed inputs. Runs once per physics tick for player 1 only.
    void preUpdate() {
        using namespace pb;

        auto* pl = PlayLayer::get();
        if (!pl || this != pl->m_player1) return;
        auto* layer = static_cast<GJBaseGameLayer*>(pl);
        bool const dual = pl->m_gameState.m_isDualMode && pl->m_player2;

        auto flushRaw = [&]() {
            if (g.lastSent != g.rawDown) {
                g.lastSent = g.rawDown;
                sendButton(layer, g.rawDown, g.rawIsP1);
            }
        };

        if (!enabled()) {
            // switched off mid-flight: don't lose a pending input
            if (g.delayLeft != -1 || g.pendChange) {
                g.delayLeft = -1;
                g.pendChange = false;
                flushRaw();
            }
            return;
        }

        if (g.sinceInput <= 998) ++g.sinceInput;

        if (m_isShip || (dual && pl->m_player2->m_isShip)) {
            g.delayLeft = -1;
            g.pendChange = false;
            flushRaw();
            return;
        }

        if (g.delayLeft == 0) {
            g.lastSent = g.pendDown;
            sendButton(layer, g.pendDown, g.rawIsP1);
            if (g.pendChange) {
                g.delayLeft = -2;
                g.pendChange = false;
            }
            else {
                g.delayLeft = -1;
            }
        }
        else if (g.delayLeft > 0) {
            --g.delayLeft;
        }
        else if (g.delayLeft == -1) {
            flushRaw();
        }
        else if (g.delayLeft == -2) {
            bool const inverse = !g.pendDown;
            g.lastSent = inverse;
            sendButton(layer, inverse, g.rawIsP1);
            g.pendChange = false;
            g.delayLeft = -1;
        }
    }

    void incrementJumps() {
        if (pb::g.simulating) return;
        PlayerObject::incrementJumps();
    }

    void ringJump(RingObject* object, bool skipCheck) {
        if (pb::g.simulating) return;
        PlayerObject::ringJump(object, skipCheck);
    }

    void playSpiderDashEffect(CCPoint from, CCPoint to) {
        if (pb::g.simulating) return;
        PlayerObject::playSpiderDashEffect(from, to);
    }
};

class $modify(PBPlayLayer, PlayLayer) {
#if GEODE_COMP_GD_VERSION >= 22090
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        if (!PlayLayer::init(level, dontCreateObjects)) return false;
        pb::setupGhosts(this);
        return true;
    }
#else
    bool init(GJGameLevel* level, bool useReplay, bool dontCreateObjects) {
        if (!PlayLayer::init(level, useReplay, dontCreateObjects)) return false;
        pb::setupGhosts(this);
        return true;
    }
#endif

    void onQuit() {
        PlayLayer::onQuit();
        pb::releaseGhosts();
        pb::resetRuntime();
    }

    void resetLevel() {
        pb::g.delayLeft = -1;
        pb::g.pendChange = false;
        pb::g.lastSent = false;
        pb::g.rapid = 0;
        pb::g.sinceInput = 999;
        PlayLayer::resetLevel();
    }

    void playEndAnimationToPos(CCPoint position) {
        if (pb::g.simulating) return;
        PlayLayer::playEndAnimationToPos(position);
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        // The ghost "dies" silently; that is how the simulation learns it would have crashed.
        if (pb::g.simulating && (player == pb::g.ghost1 || player == pb::g.ghost2)) {
            pb::g.hit = true;
            return;
        }
        pb::g.delayLeft = -1;
        pb::g.pendChange = false;
        pb::g.lastSent = false;
        pb::g.rapid = 0;
        PlayLayer::destroyPlayer(player, object);
    }
};

class $modify(PBEditorLayer, LevelEditorLayer) {
    bool init(GJGameLevel* level, bool noUI) {
        bool const ok = LevelEditorLayer::init(level, noUI);
        pb::releaseGhosts();
        pb::resetRuntime();
        return ok;
    }
};

class $modify(PBHardStreak, HardStreak) {
    void addPoint(CCPoint point) {
        if (pb::g.simulating) return;
        HardStreak::addPoint(point);
    }
};

class $modify(PBGameObject, GameObject) {
    void playShineEffect() {
        if (pb::g.simulating) return;
        GameObject::playShineEffect();
    }
};

class $modify(PBEffectGameObject, EffectGameObject) {
    void triggerObject(GJBaseGameLayer* layer, int uniqueID, GDVec<int> const* remapKeys) {
        if (pb::g.simulating) return;
        EffectGameObject::triggerObject(layer, uniqueID, remapKeys);
    }
};
