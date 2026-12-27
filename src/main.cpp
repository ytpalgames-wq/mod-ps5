#include <Geode/Geode.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>

#include <Windows.h>
#include <Xinput.h>
#pragma comment(lib, "xinput.lib")

#include <chrono>

using namespace geode::prelude;

// Los botones (X para saltar, flechas para moverse, Options para pausar) los
// maneja el propio juego mediante Steam Input. Este mod agrega la vibracion.
namespace rumble {
    using Clock = std::chrono::steady_clock;

    Clock::time_point endTime;
    float currentPower = 0.f;
    bool active = false;

    void send(float power) {
        XINPUT_VIBRATION v{};
        v.wLeftMotorSpeed = static_cast<WORD>(power * 65535.f);
        v.wRightMotorSpeed = static_cast<WORD>(power * 65535.f);
        for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
            XINPUT_STATE state{};
            if (XInputGetState(i, &state) == ERROR_SUCCESS) {
                XInputSetState(i, &v);
            }
        }
    }

    void play(float power, int milliseconds) {
        power *= static_cast<float>(Mod::get()->getSettingValue<double>("intensidad"));
        if (power <= 0.f) return;
        // una vibracion suave no interrumpe a una mas fuerte
        if (active && power < currentPower) return;
        currentPower = power;
        endTime = Clock::now() + std::chrono::milliseconds(milliseconds);
        active = true;
        send(power);
    }

    void update() {
        if (active && Clock::now() >= endTime) {
            active = false;
            send(0.f);
        }
    }

    bool enabled(char const* key) {
        return Mod::get()->getSettingValue<bool>(key);
    }

    bool isLevelPlayer(PlayerObject* player) {
        auto layer = PlayLayer::get();
        return layer && (player == layer->m_player1 || player == layer->m_player2);
    }
}

class $modify(CCScheduler) {
    void update(float dt) {
        CCScheduler::update(dt);
        rumble::update();
    }
};

class $modify(PlayerObject) {
    void incrementJumps() {
        PlayerObject::incrementJumps();
        if (rumble::isLevelPlayer(this) && rumble::enabled("salto")) {
            rumble::play(0.25f, 50);
        }
    }

    void ringJump(RingObject* object, bool skipCheck) {
        bool before = m_ringJumpedSincePress;
        PlayerObject::ringJump(object, skipCheck);
        if (!before && m_ringJumpedSincePress &&
            rumble::isLevelPlayer(this) && rumble::enabled("orbes")) {
            rumble::play(0.45f, 80);
        }
    }

    void bumpPlayer(float bumpMod, int objectType, bool noEffects, GameObject* object) {
        PlayerObject::bumpPlayer(bumpMod, objectType, noEffects, object);
        if (rumble::isLevelPlayer(this) && rumble::enabled("orbes")) {
            rumble::play(0.5f, 90);
        }
    }

    void playerDestroyed(bool noEffects) {
        PlayerObject::playerDestroyed(noEffects);
        if (rumble::isLevelPlayer(this) && rumble::enabled("muerte")) {
            rumble::play(1.f, 300);
        }
    }
};

class $modify(PlayLayer) {
    void levelComplete() {
        PlayLayer::levelComplete();
        if (rumble::enabled("completar")) {
            rumble::play(0.8f, 800);
        }
    }
};
