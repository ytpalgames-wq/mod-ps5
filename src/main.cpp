#include <Geode/Geode.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/utils/Keyboard.hpp>

#include <Windows.h>
#include <SetupAPI.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <Xinput.h>
#pragma comment(lib, "xinput.lib")
#pragma comment(lib, "hid.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "user32.lib")

#include <chrono>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace geode::prelude;

// Lee el DualSense (PS5) directamente por USB o Bluetooth, sin Steam Input.
// Si ya hay un mando XInput (Steam Input / DS4Windows), el juego lo maneja
// solo y el mod no repite los botones.
namespace pad {
    using Clock = std::chrono::steady_clock;

    HANDLE device = INVALID_HANDLE_VALUE;
    HANDLE readEvent = nullptr;
    HANDLE writeEvent = nullptr;
    OVERLAPPED readOv{};
    OVERLAPPED writeOv{};
    std::vector<uint8_t> input;
    std::vector<uint8_t> output;
    bool reading = false;
    bool writing = false;
    bool bluetooth = false;
    uint8_t sequence = 0;
    Clock::time_point nextSearch{};

    float wantedRumble = 0.f;
    float sentRumble = 0.f;

    enum Button {
        Cross, Circle, Square, Triangle, L1, R1, L2, R2, Create, Options, L3, R3,
        Up, Down, Left, Right,
        LUp, LDown, LLeft, LRight, RUp, RDown, RLeft, RRight,
        Count
    };

    enumKeyCodes const keys[Count] = {
        CONTROLLER_A, CONTROLLER_B, CONTROLLER_X, CONTROLLER_Y,
        CONTROLLER_LB, CONTROLLER_RB, CONTROLLER_LT, CONTROLLER_RT,
        CONTROLLER_Back, CONTROLLER_Start, CONTROLLER_L3, CONTROLLER_R3,
        CONTROLLER_Up, CONTROLLER_Down, CONTROLLER_Left, CONTROLLER_Right,
        CONTROLLER_LTHUMBSTICK_UP, CONTROLLER_LTHUMBSTICK_DOWN,
        CONTROLLER_LTHUMBSTICK_LEFT, CONTROLLER_LTHUMBSTICK_RIGHT,
        CONTROLLER_RTHUMBSTICK_UP, CONTROLLER_RTHUMBSTICK_DOWN,
        CONTROLLER_RTHUMBSTICK_LEFT, CONTROLLER_RTHUMBSTICK_RIGHT
    };

    bool held[Count] = {};
    float stickX = 0.f;
    float stickY = 0.f;
    bool mouseDown = false;

    bool inMenu() {
        auto layer = PlayLayer::get();
        return !layer || layer->m_isPaused || layer->m_hasCompletedLevel;
    }

    bool gameFocused() {
        DWORD process = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &process);
        return process == GetCurrentProcessId();
    }

    bool hasXInput() {
        static Clock::time_point next{};
        static bool found = false;
        if (Clock::now() >= next) {
            next = Clock::now() + std::chrono::seconds(2);
            found = false;
            for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
                XINPUT_STATE state{};
                if (XInputGetState(i, &state) == ERROR_SUCCESS) found = true;
            }
        }
        return found;
    }

    void mouseClick(bool down) {
        INPUT event{};
        event.type = INPUT_MOUSE;
        event.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
        SendInput(1, &event, sizeof(event));
        mouseDown = down;
    }

    void send(Button button, bool down) {
        // en los menus, X hace clic donde esta el cursor
        if (button == Cross) {
            if (down && inMenu()) mouseClick(true);
            else if (!down && mouseDown) mouseClick(false);
        }

        KeyboardInputData data(
            keys[button],
            down ? KeyboardInputData::Action::Press : KeyboardInputData::Action::Release,
            {},
            geode::utils::getInputTimestamp(),
            KeyboardModifier::None
        );
        if (KeyboardInputEvent(data.key).send(data) == ListenerResult::Stop) return;

        if (button == Create) {
            if (down) CCDirector::get()->getKeypadDispatcher()->dispatchKeypadMSG(kTypeBackClicked);
            return;
        }
        CCKeyboardDispatcher::get()->dispatchKeyboardMSG(data.key, down, false, data.timestamp);
    }

    void set(Button button, bool down) {
        if (held[button] == down) return;
        held[button] = down;
        send(button, down);
    }

    void releaseAll() {
        stickX = stickY = 0.f;
        for (int i = 0; i < Count; ++i) set(static_cast<Button>(i), false);
    }

    void close() {
        releaseAll();
        if (device != INVALID_HANDLE_VALUE) {
            CancelIo(device);
            DWORD bytes = 0;
            if (reading) GetOverlappedResult(device, &readOv, &bytes, TRUE);
            if (writing) GetOverlappedResult(device, &writeOv, &bytes, TRUE);
            CloseHandle(device);
        }
        device = INVALID_HANDLE_VALUE;
        reading = writing = false;
        sentRumble = 0.f;
    }

    bool tryOpen(wchar_t const* path) {
        HANDLE handle = CreateFileW(
            path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr
        );
        if (handle == INVALID_HANDLE_VALUE) return false;

        HIDD_ATTRIBUTES info{};
        info.Size = sizeof(info);
        PHIDP_PREPARSED_DATA parsed = nullptr;
        HIDP_CAPS caps{};
        bool ok = HidD_GetAttributes(handle, &info) &&
            info.VendorID == 0x054C &&
            (info.ProductID == 0x0CE6 || info.ProductID == 0x0DF2) &&
            HidD_GetPreparsedData(handle, &parsed);
        if (ok) ok = HidP_GetCaps(parsed, &caps) == HIDP_STATUS_SUCCESS;
        if (parsed) HidD_FreePreparsedData(parsed);
        if (!ok || caps.InputReportByteLength < 10 || caps.OutputReportByteLength < 48) {
            CloseHandle(handle);
            return false;
        }

        device = handle;
        bluetooth = caps.InputReportByteLength > 64;
        input.assign(caps.InputReportByteLength, 0);
        output.assign(caps.OutputReportByteLength, 0);
        if (bluetooth) {
            // pedir este informe activa el modo completo por Bluetooth
            uint8_t feature[128] = { 0x05 };
            ULONG size = caps.FeatureReportByteLength;
            if (size > 0 && size <= sizeof(feature)) HidD_GetFeature(device, feature, size);
        }
        log::info("DualSense conectado por {}", bluetooth ? "Bluetooth" : "USB");
        return true;
    }

    void search() {
        if (Clock::now() < nextSearch) return;
        nextSearch = Clock::now() + std::chrono::seconds(2);

        GUID guid;
        HidD_GetHidGuid(&guid);
        HDEVINFO list = SetupDiGetClassDevsW(&guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        if (list == INVALID_HANDLE_VALUE) return;

        SP_DEVICE_INTERFACE_DATA item{};
        item.cbSize = sizeof(item);
        for (DWORD i = 0; SetupDiEnumDeviceInterfaces(list, nullptr, &guid, i, &item); ++i) {
            DWORD size = 0;
            SetupDiGetDeviceInterfaceDetailW(list, &item, nullptr, 0, &size, nullptr);
            if (size == 0) continue;
            std::vector<uint8_t> buffer(size);
            auto detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buffer.data());
            detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
            if (SetupDiGetDeviceInterfaceDetailW(list, &item, detail, size, nullptr, nullptr) &&
                tryOpen(detail->DevicePath)) break;
        }
        SetupDiDestroyDeviceInfoList(list);
    }

    void parse(size_t length) {
        size_t sticks, buttons;
        if (input[0] == 0x31 && length >= 12) { sticks = 2; buttons = 9; }
        else if (input[0] == 0x01 && !bluetooth && length >= 11) { sticks = 1; buttons = 8; }
        else if (input[0] == 0x01 && bluetooth && length >= 10) { sticks = 1; buttons = 5; }
        else return;

        uint8_t a = input[buttons];
        uint8_t b = input[buttons + 1];
        int hat = a & 0x0F;

        set(Square, a & 0x10);
        set(Cross, a & 0x20);
        set(Circle, a & 0x40);
        set(Triangle, a & 0x80);
        set(L1, b & 0x01);
        set(R1, b & 0x02);
        set(L2, b & 0x04);
        set(R2, b & 0x08);
        set(Create, b & 0x10);
        set(Options, b & 0x20);
        set(L3, b & 0x40);
        set(R3, b & 0x80);
        set(Up, hat == 7 || hat == 0 || hat == 1);
        set(Right, hat >= 1 && hat <= 3);
        set(Down, hat >= 3 && hat <= 5);
        set(Left, hat >= 5 && hat <= 7);

        auto axis = [&](size_t offset) { return (static_cast<int>(input[sticks + offset]) - 128) / 127.f; };
        float lx = axis(0), ly = axis(1), rx = axis(2), ry = axis(3);
        float const zone = 0.4f;
        set(LLeft, lx < -zone);
        set(LRight, lx > zone);
        set(LUp, ly < -zone);
        set(LDown, ly > zone);
        set(RLeft, rx < -zone);
        set(RRight, rx > zone);
        set(RUp, ry < -zone);
        set(RDown, ry > zone);

        // cualquiera de las dos palancas mueve el cursor en los menus
        auto dead = [](float v) { return v > 0.2f || v < -0.2f ? v : 0.f; };
        stickX = dead(lx) + dead(rx);
        stickY = dead(ly) + dead(ry);
    }

    void read() {
        for (int i = 0; i < 64 && device != INVALID_HANDLE_VALUE; ++i) {
            DWORD bytes = 0;
            if (!reading) {
                readOv = {};
                readOv.hEvent = readEvent;
                if (!ReadFile(device, input.data(), static_cast<DWORD>(input.size()), nullptr, &readOv) &&
                    GetLastError() != ERROR_IO_PENDING) {
                    close();
                    return;
                }
                reading = true;
            }
            if (!GetOverlappedResult(device, &readOv, &bytes, FALSE)) {
                if (GetLastError() != ERROR_IO_INCOMPLETE) close();
                return;
            }
            reading = false;
            parse(bytes);
        }
    }

    uint32_t crc32(uint32_t crc, uint8_t const* data, size_t size) {
        for (size_t i = 0; i < size; ++i) {
            crc ^= data[i];
            for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
        return crc;
    }

    void writeRumble() {
        if (device == INVALID_HANDLE_VALUE) return;
        DWORD bytes = 0;
        if (writing) {
            if (!GetOverlappedResult(device, &writeOv, &bytes, FALSE) &&
                GetLastError() == ERROR_IO_INCOMPLETE) return;
            writing = false;
        }
        if (wantedRumble == sentRumble) return;

        std::memset(output.data(), 0, output.size());
        auto motor = static_cast<uint8_t>(wantedRumble * 255.f);
        size_t start = 1;
        if (bluetooth) {
            if (output.size() < 78) return;
            output[0] = 0x31;
            output[1] = static_cast<uint8_t>(sequence << 4);
            sequence = (sequence + 1) & 0x0F;
            output[2] = 0x10;
            start = 3;
        }
        else output[0] = 0x02;

        output[start] = 0x03;       // activar motores
        output[start + 2] = motor;  // derecho
        output[start + 3] = motor;  // izquierdo

        if (bluetooth) {
            uint8_t const seed = 0xA2;
            uint32_t crc = ~crc32(crc32(0xFFFFFFFFu, &seed, 1), output.data(), 74);
            for (int i = 0; i < 4; ++i) output[74 + i] = static_cast<uint8_t>(crc >> (8 * i));
        }

        writeOv = {};
        writeOv.hEvent = writeEvent;
        if (!WriteFile(device, output.data(), static_cast<DWORD>(output.size()), nullptr, &writeOv) &&
            GetLastError() != ERROR_IO_PENDING) return;
        writing = true;
        sentRumble = wantedRumble;
    }

    void moveCursor(float dt) {
        if (!inMenu() || (stickX == 0.f && stickY == 0.f)) return;
        POINT point;
        if (!GetCursorPos(&point)) return;
        float const speed = 900.f;
        SetCursorPos(
            point.x + static_cast<int>(stickX * speed * dt),
            point.y + static_cast<int>(stickY * speed * dt)
        );
    }

    void update(float dt) {
        if (!readEvent) {
            readEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            writeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        }
        if (hasXInput()) {
            if (device != INVALID_HANDLE_VALUE) close();
            return;
        }
        if (device == INVALID_HANDLE_VALUE) search();
        if (device == INVALID_HANDLE_VALUE) return;
        if (!gameFocused()) {
            releaseAll();
            wantedRumble = 0.f;
            writeRumble();
            return;
        }
        read();
        moveCursor(dt);
        writeRumble();
    }
}

namespace rumble {
    using Clock = std::chrono::steady_clock;

    Clock::time_point endTime;
    float currentPower = 0.f;
    bool active = false;

    void send(float power) {
        pad::wantedRumble = power;
        pad::writeRumble();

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
        // dt puede venir escalado, asi que se limita para el cursor
        pad::update(dt < 0.05f ? dt : 0.05f);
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
