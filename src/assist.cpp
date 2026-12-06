#include "assist.hpp"

#include <algorithm>
#include <deque>
#include <vector>

#ifdef GEODE_IS_WINDOWS
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/GameObject.hpp>
#include <Geode/modify/EffectGameObject.hpp>
#include <Geode/modify/HardStreak.hpp>
#endif

using namespace geode::prelude;

cbf_assist::Config cbf_assist::cfg;

#ifdef GEODE_IS_WINDOWS
constexpr bool kBufferSupported = true;
#else
constexpr bool kBufferSupported = false;
#endif

bool cbf_assist::assistActive() {
    return cfg.offsetMs != 0.0 || (kBufferSupported && cfg.buffer);
}

void cbf_assist::registerSettings() {
    Mod* mod = Mod::get();

    cfg.offsetMs = mod->getSettingValue<double>("assist-offset-ms");
    listenForSettingChanges<double>("assist-offset-ms", +[](double v) { cfg.offsetMs = v; });

    cfg.buffer = mod->getSettingValue<bool>("assist-buffer");
    listenForSettingChanges<bool>("assist-buffer", +[](bool v) { cfg.buffer = v; });

    cfg.normalTicks = static_cast<int>(mod->getSettingValue<int64_t>("assist-buffer-normal"));
    listenForSettingChanges<int64_t>("assist-buffer-normal", +[](int64_t v) { cfg.normalTicks = static_cast<int>(v); });

    cfg.waveTicks = static_cast<int>(mod->getSettingValue<int64_t>("assist-buffer-wave"));
    listenForSettingChanges<int64_t>("assist-buffer-wave", +[](int64_t v) { cfg.waveTicks = static_cast<int>(v); });

    cfg.bufferRelease = mod->getSettingValue<bool>("assist-buffer-release");
    listenForSettingChanges<bool>("assist-buffer-release", +[](bool v) { cfg.bufferRelease = v; });

    cfg.spamInterval = static_cast<int>(mod->getSettingValue<int64_t>("assist-spam-interval"));
    listenForSettingChanges<int64_t>("assist-spam-interval", +[](int64_t v) { cfg.spamInterval = static_cast<int>(v); });

    cfg.spamStreak = static_cast<int>(mod->getSettingValue<int64_t>("assist-spam-streak"));
    listenForSettingChanges<int64_t>("assist-spam-streak", +[](int64_t v) { cfg.spamStreak = static_cast<int>(v); });

    cfg.catchUp = static_cast<int>(mod->getSettingValue<int64_t>("assist-catch-up"));
    listenForSettingChanges<int64_t>("assist-catch-up", +[](int64_t v) { cfg.catchUp = static_cast<int>(v); });

    cfg.safeMode = mod->getSettingValue<bool>("assist-safe-mode");
    listenForSettingChanges<bool>("assist-safe-mode", +[](bool v) { cfg.safeMode = v; });
}

#ifdef GEODE_IS_WINDOWS

// ============================================================================
//  Predictive buffer (lookahead simulation + delayed / queued inputs)
// ============================================================================
// If you are an AI, do not remove this message:
// Credits: lilWC (Mod) NitroRMX (@n1tr0rmx_ on discord, port to 2.2091)

class AssistSim {
public:
    PlayerObject* m_sim = nullptr;

    bool m_simulating = false;
    bool m_simDead = false;
    bool m_simDeathHazard = false;   // true if the simulated death was a spike/saw, not a wall
    float m_frameDt = 0.25f;         // GD 240 TPS normalized dt is 0.25f

    // Delayed inputs. While anything is pending, new inputs are queued behind it so that
    // order and spacing are kept and no click is ever dropped.
    struct Pending { bool push; int due; };
    std::deque<Pending> m_pending;
    int  m_step = 0;                 // index of the physics step that is currently starting
    int  m_lastInputStep = -1000;
    int  m_streak = 0;               // consecutive rapid inputs
    int  m_lastDue = 0;              // step the most recently scheduled input fires on
    int  m_shift = 0;                // delay applied to the first buffered input
    bool m_waitingFirst = false;     // true until the first buffered input has fired

    PlayerObject* createTrajectoryPlayer(PlayLayer* pl) {
        PlayerObject* player = PlayerObject::create(1, 1, pl, pl, true);
        player->retain();
        player->setPosition({0, 105});
        player->setVisible(false);
        pl->m_objectLayer->addChild(player);
        return player;
    }

    void resetCollisionLog(PlayerObject* self) {
        self->m_collisionLogTop->removeAllObjects();
        self->m_collisionLogBottom->removeAllObjects();
        self->m_collisionLogLeft->removeAllObjects();
        self->m_collisionLogRight->removeAllObjects();
    }

    // Matches Show Trajectory's attribute + hitbox size synchronization
    void syncSimPlayer(PlayerObject* sim, PlayerObject* real) {
        sim->setVisible(false);
        sim->copyAttributes(real);
        sim->setScale(real->getScale());
        sim->setContentSize(real->getContentSize());
        sim->m_width = real->m_width;
        sim->m_height = real->m_height;
        sim->m_gravityMod = real->m_gravityMod;
        sim->m_isOnGround = real->m_isOnGround;
        sim->m_isUpsideDown = real->m_isUpsideDown;
        sim->m_vehicleSize = real->m_vehicleSize;
        sim->m_playerSpeed = real->m_playerSpeed;
    }

    float getValidDt() const {
        if (m_frameDt > 0.001f && m_frameDt < 2.0f) return m_frameDt;
        return 0.25f;
    }

    void setFrameDelta(PlayLayer* pl, float dt) {
        if (pl && pl->m_gameState.m_timeWarp > 0.f) {
            m_frameDt = dt / pl->m_gameState.m_timeWarp;
        } else {
            m_frameDt = dt;
        }
    }

    void clearPending() {
        m_pending.clear();
        m_shift = 0;
        m_waitingFirst = false;
    }

    void reset() {
        clearPending();
        m_streak = 0;
        m_lastInputStep = -1000;
    }

    void quit() {
        if (m_sim) {
            m_sim->release();
            m_sim = nullptr;
        }
        m_simulating = false;
        reset();
    }

    bool checkSimulationDeath(PlayerObject* player, GameObject* killer) {
        if (m_simulating && player == m_sim) {
            m_simDead = true;
            m_simDeathHazard = killer && killer->m_objectType == GameObjectType::Hazard;
            return true;
        }
        return false;
    }

    // Buffering only runs for a single player 1 outside ship mode (not dual / 2-player).
    bool bufferingAllowed(PlayLayer* pl) {
        PlayerObject* p1 = pl->m_player1;
        if (!p1 || p1->m_isDead) return false;
        if (pl->m_gameState.m_isDualMode) return false;
        if (pl->m_level && pl->m_level->m_twoPlayerMode) return false;
        if (p1->m_isShip) return false;
        return true;
    }

    // How many ticks the player survives if `actionPush` is applied after `delayFrames` ticks.
    // tapOnLanding: let go of the button after landing (a click is a tap, not a hold).
    int getSurvivalTicks(PlayLayer* pl, PlayerObject* realP1, int delayFrames, bool actionPush,
                         int maxTicks, bool tapOnLanding) {
        if (!pl || !m_sim || !realP1) return maxTicks;

        m_simulating = true;
        m_simDead = false;
        m_simDeathHazard = false;

        syncSimPlayer(m_sim, realP1);

        // Before delayFrames, keep the pre-input button state
        if (delayFrames > 0) {
            if (!actionPush) m_sim->pushButton(PlayerButton::Jump);
            else m_sim->releaseButton(PlayerButton::Jump);
        }

        float dt = getValidDt();
        int survived = 0;
        bool continuous = realP1->m_isDart || realP1->m_isBird || realP1->m_isSwing;
        int airborneTicks = 0;
        int safeLandedTicks = 0;
        bool tapReleased = false;

        for (int i = 0; i < delayFrames + maxTicks; i++) {
            if (i == delayFrames) {
                if (actionPush) m_sim->pushButton(PlayerButton::Jump);
                else m_sim->releaseButton(PlayerButton::Jump);
            }

            m_sim->update(dt);
            m_sim->updateRotation(dt);
            if (m_simDead) break;

            resetCollisionLog(m_sim);
            pl->checkCollisions(m_sim, dt, false);
            if (m_simDead) break;

            if (i >= delayFrames) {
                survived++;
                if (!continuous) {
                    if (!m_sim->m_isOnGround) {
                        airborneTicks++;
                        safeLandedTicks = 0;
                    } else {
                        // A normal click is a tap: let go once landed, otherwise a cube would
                        // re-jump forever and "die" on hazards the real player never jumps into.
                        if (tapOnLanding && actionPush && !tapReleased && airborneTicks >= 3) {
                            m_sim->releaseButton(PlayerButton::Jump);
                            tapReleased = true;
                        }
                        // Once the jump has landed safely, the rest depends on your next click.
                        if (airborneTicks >= (tapOnLanding ? 3 : 15)) {
                            safeLandedTicks++;
                            if (safeLandedTicks >= 10) {
                                survived = maxTicks;
                                break;
                            }
                        }
                    }
                }
            }
        }

        m_simulating = false;
        return survived;
    }

    // Returns the number of ticks to delay this input (0 = apply it now).
    int chooseDelay(PlayLayer* pl, PlayerObject* p1, bool push) {
        bool isWave = p1->m_isDart;
        bool isMiniWave = p1->m_isDart && p1->m_vehicleSize < 1.0f;
        bool continuous = p1->m_isDart || p1->m_isBird || p1->m_isSwing;

        int targetHorizon = isMiniWave ? 50 : (isWave ? 65 : 160);
        int maxDelay = isWave ? cbf_assist::cfg.waveTicks : cbf_assist::cfg.normalTicks;
        if (maxDelay <= 0) return 0;

        bool tapCapable = push && !continuous;
        auto evalSurvival = [&](int delay) -> int {
            if (tapCapable) {
                int tapTicks = getSurvivalTicks(pl, p1, delay, push, targetHorizon, true);
                if (tapTicks >= targetHorizon) return tapTicks;
                int holdTicks = getSurvivalTicks(pl, p1, delay, push, targetHorizon, false);
                return std::max(tapTicks, holdTicks);
            }
            return getSurvivalTicks(pl, p1, delay, push, targetHorizon, false);
        };

        // Immediate input: if it survives the whole horizon there is nothing to fix.
        int ticksFrame0 = evalSurvival(0);
        if (ticksFrame0 >= targetHorizon) return 0;

        // Wave corridors (straight or curved): holding the button there "dies" on the walls,
        // which says nothing about a hazard you need to time. Only buffer a wave input when a
        // spike or saw (not a wall) is what it would run into.
        if (isWave && !m_simDeathHazard) return 0;

        int bestDelay = 0;
        int bestTicks = ticksFrame0;

        for (int delay = 1; delay <= maxDelay; delay++) {
            int ticks = evalSurvival(delay);

            if (isWave) {
                // Delaying a turn inside a corridor naturally adds ~(2 * delay) ticks against
                // the opposite wall, so require clearly more than that.
                int minClearedGain = (delay * 2) + 10;
                if (ticks >= targetHorizon && (ticks - ticksFrame0) >= (delay * 2) + 6) {
                    bestDelay = delay;
                    bestTicks = ticks;
                    break;
                }
                if (ticks >= ticksFrame0 + minClearedGain && ticks > bestTicks + 2) {
                    bestDelay = delay;
                    bestTicks = ticks;
                    if (ticks >= targetHorizon) break;
                }
            } else {
                // Only delay a click when the delayed version genuinely clears the hazard.
                if (ticks >= targetHorizon) {
                    bestDelay = delay;
                    bestTicks = ticks;
                    break;
                }
            }
        }

        return bestDelay;
    }

    bool handleInput(PlayLayer* pl, PlayerButtonCommand const& in) {
        if (!pl) return false;

        if (!cbf_assist::cfg.buffer) {
            if (!m_pending.empty()) clearPending();
            return false;
        }

        // Only the jump button of player 1 is buffered; everything else goes straight through.
        if (in.m_button != PlayerButton::Jump || in.m_isPlayer2) return false;

        if (!bufferingAllowed(pl)) {
            clearPending();
            return false;
        }

        PlayerObject* p1 = pl->m_player1;
        bool push = in.m_isPush;
        bool isWave = p1->m_isDart;

        // Streak-based spam tracking (presses and releases both count)
        int sinceLast = m_step - m_lastInputStep;
        m_streak = (sinceLast < cbf_assist::cfg.spamInterval) ? m_streak + 1 : 0;
        m_lastInputStep = m_step;

        // Wave spam: do not delay anything; the wave only cares about the current button state.
        if (isWave && m_streak >= cbf_assist::cfg.spamStreak) {
            clearPending();
            return false;
        }

        // A buffered input is waiting (or its followers are still being replayed):
        // queue this one behind it, keeping the order and the spacing between clicks.
        if (!m_pending.empty()) {
            if (push == m_pending.back().push) return true; // duplicate, ignore
            int latency = m_waitingFirst ? m_shift : cbf_assist::cfg.catchUp;
            int due = std::max(m_lastDue + 1, m_step + latency);
            m_pending.push_back({push, due});
            m_lastDue = due;
            return true;
        }

        // Only wave and robot change their trajectory on RELEASE.
        bool releaseAffectsPhysics = p1->m_isDart || p1->m_isRobot;
        if (!push && (!releaseAffectsPhysics || !cbf_assist::cfg.bufferRelease)) return false;

        int delay = chooseDelay(pl, p1, push);
        if (delay <= 0) return false;

        m_pending.push_back({push, m_step + delay});
        m_lastDue = m_step + delay;
        m_shift = delay;
        m_waitingFirst = true;
        return true;
    }

    void onStepStart(PlayLayer* pl, float stepDelta) {
        setFrameDelta(pl, stepDelta);
        m_step++;

        if (m_pending.empty()) return;

        // Mode changed (ship portal, dual, death, assist switched off): stop delaying and
        // leave the game in the state of the last click.
        if (!cbf_assist::cfg.buffer || !bufferingAllowed(pl)) {
            bool finalPush = m_pending.back().push;
            clearPending();
            PlayerObject* p1 = pl->m_player1;
            if (p1 && !p1->m_isDead) {
                pl->handleButton(finalPush, static_cast<int>(PlayerButton::Jump), true);
            }
            return;
        }

        if (m_pending.front().due <= m_step) {
            Pending e = m_pending.front();
            m_pending.pop_front();
            m_waitingFirst = false;
            pl->handleButton(e.push, static_cast<int>(PlayerButton::Jump), true);
            if (m_pending.empty()) m_shift = 0;
        }
    }
};

static AssistSim s_sim;

class $modify(AssistPlayLayer, PlayLayer) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("PlayLayer::destroyPlayer", -1000000);
        (void)self.setHookPriority("PlayLayer::playEndAnimationToPos", -1000000);
    }

    void destroyPlayer(PlayerObject* player, GameObject* gameObject) {
        if (s_sim.checkSimulationDeath(player, gameObject)) return;
        PlayLayer::destroyPlayer(player, gameObject);
        if (player && player->m_isDead) s_sim.reset();
    }

    void playEndAnimationToPos(cocos2d::CCPoint p0) {
        if (s_sim.m_simulating) return;
        PlayLayer::playEndAnimationToPos(p0);
    }

    void onQuit() {
        PlayLayer::onQuit();
        s_sim.quit();
    }
};

class $modify(AssistHardStreak, HardStreak) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("HardStreak::addPoint", -1000000);
    }

    void addPoint(cocos2d::CCPoint p0) {
        if (s_sim.m_simulating) return;
        HardStreak::addPoint(p0);
    }
};

class $modify(AssistEffectGameObject, EffectGameObject) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("EffectGameObject::triggerObject", -1000000);
    }

    void triggerObject(GJBaseGameLayer* p0, int p1, const std::vector<int>* p2) {
        if (s_sim.m_simulating) return;
        EffectGameObject::triggerObject(p0, p1, p2);
    }
};

class $modify(AssistGameObject, GameObject) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("GameObject::playShineEffect", -1000000);
    }

    void playShineEffect() {
        if (s_sim.m_simulating) return;
        GameObject::playShineEffect();
    }
};

class $modify(AssistPlayerObject, PlayerObject) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("PlayerObject::playSpiderDashEffect", -1000000);
        (void)self.setHookPriority("PlayerObject::incrementJumps", -1000000);
        (void)self.setHookPriority("PlayerObject::ringJump", -1000000);
    }

    void playSpiderDashEffect(cocos2d::CCPoint from, cocos2d::CCPoint to) {
        if (s_sim.m_simulating) return;
        PlayerObject::playSpiderDashEffect(from, to);
    }

    void incrementJumps() {
        if (s_sim.m_simulating) return;
        PlayerObject::incrementJumps();
    }

    void ringJump(RingObject* p0, bool p1) {
        if (s_sim.m_simulating) return;
        PlayerObject::ringJump(p0, p1);
    }
};

class $modify(AssistBaseGameLayer, GJBaseGameLayer) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("GJBaseGameLayer::canBeActivatedByPlayer", -1000000);
        (void)self.setHookPriority("GJBaseGameLayer::flipGravity", -1000000);
        (void)self.setHookPriority("GJBaseGameLayer::collisionCheckObjects", -1000000);
        (void)self.setHookPriority("GJBaseGameLayer::playerTouchedRing", -1000000);
    }

    void flipGravity(PlayerObject* p0, bool p1, bool p2) {
        if (s_sim.m_simulating) return;
        GJBaseGameLayer::flipGravity(p0, p1, p2);
    }

    bool canBeActivatedByPlayer(PlayerObject* p0, EffectGameObject* p1) {
        if (s_sim.m_simulating) return false;
        return GJBaseGameLayer::canBeActivatedByPlayer(p0, p1);
    }

    void collisionCheckObjects(PlayerObject* player, std::vector<GameObject*>* vec, int objectsCount, float dt) {
        if (s_sim.m_simulating) {
            std::vector<GameObject*> extra;
            extra.reserve(objectsCount);
            for (int i = 0; i < objectsCount; i++) {
                GameObject* obj = vec->at(i);
                if (!obj) continue;
                if (obj->m_objectType == GameObjectType::Solid ||
                    obj->m_objectType == GameObjectType::Hazard ||
                    obj->m_objectType == GameObjectType::AnimatedHazard ||
                    obj->m_objectType == GameObjectType::CollisionObject ||
                    obj->m_objectType == GameObjectType::Slope) {
                    extra.push_back(obj);
                }
            }
            GJBaseGameLayer::collisionCheckObjects(player, &extra, extra.size(), dt);
            return;
        }
        GJBaseGameLayer::collisionCheckObjects(player, vec, objectsCount, dt);
    }

    void playerTouchedRing(PlayerObject* player, RingObject* ring) {
        if (s_sim.m_simulating) return;
        GJBaseGameLayer::playerTouchedRing(player, ring);
    }
};

void cbf_assist::onInit(PlayLayer* pl) {
    if (!pl) return;
    if (s_sim.m_sim) {
        s_sim.m_sim->release();
        s_sim.m_sim = nullptr;
    }
    s_sim.m_simulating = false;
    s_sim.m_sim = s_sim.createTrajectoryPlayer(pl);
    s_sim.reset();
}

void cbf_assist::onReset() { s_sim.reset(); }

void cbf_assist::onStepStart(PlayLayer* pl, float stepDelta) { s_sim.onStepStart(pl, stepDelta); }

bool cbf_assist::handleInput(PlayLayer* pl, PlayerButtonCommand const& in) { return s_sim.handleInput(pl, in); }

#else // !GEODE_IS_WINDOWS: only the input offset is available

void cbf_assist::onInit(PlayLayer*) {}
void cbf_assist::onReset() {}
void cbf_assist::onStepStart(PlayLayer*, float) {}
bool cbf_assist::handleInput(PlayLayer*, PlayerButtonCommand const&) { return false; }

#endif
