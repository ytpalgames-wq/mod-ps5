#include <Geode/Geode.hpp>
#include <Geode/modify/CCEGLView.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/CCTextInputNode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/utils/Keyboard.hpp>
#include <Geode/ui/OverlayManager.hpp>
#include <Geode/utils/file.hpp>
#include <algorithm>
#include <fmod.hpp>

#include <Windows.h>
#include <SetupAPI.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <Xinput.h>
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "opengl32.lib")
#pragma comment(lib, "xinput.lib")
#pragma comment(lib, "hid.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "user32.lib")

#include <chrono>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <cwchar>
#include <vector>

#include "Keyboard.hpp"

using namespace geode::prelude;

// Reads the DualSense directly over USB or Bluetooth, without Steam Input.
// If an XInput pad is present (Steam Input / DS4Windows), the game already
// handles it, so buttons are not sent a second time.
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
    uint8_t color[3] = { 255, 200, 0 };  // yellow on connect
    bool changed = true;       // lights or audio settings pending
    bool needLightSetup = true;

    enum Button {
        Cross, Circle, Square, Triangle, L1, R1, L2, R2, Create, Options, L3, R3,
        Up, Down, Left, Right,
        LUp, LDown, LLeft, LRight, RUp, RDown, RLeft, RRight,
        Touch,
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
        CONTROLLER_RTHUMBSTICK_LEFT, CONTROLLER_RTHUMBSTICK_RIGHT,
        KEY_None  // touchpad click
    };

    bool held[Count] = {};
    float stickX = 0.f;
    float stickY = 0.f;
    bool mouseDown = false;
    Clock::time_point lastClick{};   // last click made with the controller
    bool typing = false;             // Cross was used on the on-screen keyboard
    bool jumping[Count] = {};        // face buttons currently acting as jump
    bool dotActive = false;
    bool batteryWarned = false;
    uint8_t leds = 0;
    uint8_t flashColor[3] = { 0, 0, 0 };
    bool flashing = false;
    Clock::time_point flashEnd{};

    bool option(char const* key) {
        return Mod::get()->getSettingValue<bool>(key);
    }

    // new best: gold blink
    Clock::time_point blinkEnd{};
    bool blinking = false;
    bool blinkOn = false;
    // music brightness (1 = full)
    float brightness = 1.f;
    float progressLevel = 1.f;
    std::vector<GameObject*> coins;  // coins picked up in this attempt
    bool routed = false;       // game audio is going to the controller
    float musicPeak = 0.3f;
    float musicAverage = 0.f;
    // touchpad swipe state
    bool touching = false;
    int touchId = 0;
    int touchX = 0;
    int touchY = 0;
    float touchDX = 0.f;
    float touchDY = 0.f;

    void blink(int milliseconds) {
        if (!option("lights") || !option("light-best")) return;
        blinkEnd = Clock::now() + std::chrono::milliseconds(milliseconds);
        blinking = changed = true;
    }

    void flash(uint8_t r, uint8_t g, uint8_t b, int milliseconds, bool coin = false) {
        if (!option("light-events") && !(coin && option("led-coins"))) return;
        flashColor[0] = r;
        flashColor[1] = g;
        flashColor[2] = b;
        flashEnd = Clock::now() + std::chrono::milliseconds(milliseconds);
        flashing = changed = true;
    }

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
        lastClick = Clock::now();
    }

    // pointer position in game coordinates
    CCPoint pointerPosition() {
        HWND window = GetForegroundWindow();
        POINT point;
        RECT area;
        if (!GetCursorPos(&point) || !ScreenToClient(window, &point) ||
            !GetClientRect(window, &area) || area.right <= 0 || area.bottom <= 0) return { -1.f, -1.f };
        auto size = CCDirector::get()->getWinSize();
        return {
            size.width * point.x / area.right,
            size.height * (area.bottom - point.y) / area.bottom
        };
    }

    bool isFaceButton(int button) {
        return button == Cross || button == Circle || button == Square || button == Triangle;
    }

    // true when the on-screen keyboard used the button
    bool keyboardInput(Button button, bool down) {
        if (button == Cross && !down && typing) {
            typing = false;
            return true;
        }
        if (!osk::isOpen() || !down) return false;
        if (button == Cross) {
            typing = osk::press(pointerPosition());
            return typing;
        }
        if (button == Circle) osk::finish();
        else if (button == Square) osk::erase();
        else if (button == Triangle) osk::type(" ");
        else return false;
        return true;
    }

    void send(Button button, bool down) {
        if (keyboardInput(button, down)) return;

        // in a level all four face buttons jump
        bool asJump = false;
        if (isFaceButton(button) && (down ? !inMenu() : jumping[button])) {
            jumping[button] = down;
            asJump = true;
            // keep jumping until the last face button is released
            for (int other : { Cross, Circle, Square, Triangle }) {
                if (other != button && jumping[other]) return;
            }
        }
        // with the pointer active, Cross only clicks
        if (button == Cross) {
            if (!down && mouseDown) {
                mouseClick(false);
                return;
            }
            if (down && dotActive && inMenu()) {
                mouseClick(true);
                return;
            }
        }
        // in menus the sticks only drive the pointer
        if (down && button >= LUp && button <= RRight && inMenu()) return;

        if (!inMenu()) {
            auto layer = PlayLayer::get();
            if (button == Touch) {
                if (down && option("touch-restart")) layer->resetLevel();
                return;
            }
            if ((button == L1 || button == R1) && layer->m_isPracticeMode && option("practice-buttons")) {
                if (down && layer->m_player1 && !layer->m_player1->m_isDead) {
                    if (button == R1) layer->markCheckpoint();
                    else layer->removeCheckpoint(false);
                }
                return;
            }
        }
        if (button == Touch) return;

        KeyboardInputData data(
            asJump ? CONTROLLER_A : keys[button],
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

    void stopDot();

    void close() {
        releaseAll();
        osk::close();
        stopDot();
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
        changed = needLightSetup = true;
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
            // requesting this report enables full mode over Bluetooth
            uint8_t feature[128] = { 0x05 };
            ULONG size = caps.FeatureReportByteLength;
            if (size > 0 && size <= sizeof(feature)) HidD_GetFeature(device, feature, size);
        }
        log::info("DualSense connected over {}", bluetooth ? "Bluetooth" : "USB");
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
        set(Touch, input[buttons + 2] & 0x02);

        // finger position (full report only)
        size_t finger = input[0] == 0x31 ? 34 : 33;
        if ((input[0] == 0x31 || !bluetooth) && length >= finger + 4) {
            bool down = !(input[finger] & 0x80);
            int id = input[finger] & 0x7F;
            int x = input[finger + 1] | ((input[finger + 2] & 0x0F) << 8);
            int y = (input[finger + 2] >> 4) | (input[finger + 3] << 4);
            if (down && touching && id == touchId && option("touch-pointer")) {
                touchDX += (x - touchX) / 1920.f;
                touchDY += (y - touchY) / 1080.f;
            }
            touching = down;
            touchId = id;
            touchX = x;
            touchY = y;
        }

        // low battery warning
        size_t status = input[0] == 0x31 ? 54 : 53;
        if ((input[0] == 0x31 || !bluetooth) && length > status) {
            int level = input[status] & 0x0F;
            int charging = input[status] >> 4;
            if (charging != 0) batteryWarned = false;
            else if (level <= 1 && !batteryWarned && option("battery-warning")) {
                batteryWarned = true;
                Notification::create("PS5 controller: low battery", NotificationIcon::Warning)->show();
            }
        }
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

        // either stick moves the pointer in menus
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

    void writeOutput() {
        if (device == INVALID_HANDLE_VALUE) return;
        DWORD bytes = 0;
        if (writing) {
            if (!GetOverlappedResult(device, &writeOv, &bytes, FALSE) &&
                GetLastError() == ERROR_IO_INCOMPLETE) return;
            writing = false;
        }
        if (wantedRumble == sentRumble && !changed) return;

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

        output[start] = 0x03;       // enable motors
        output[start + 2] = motor;  // right
        output[start + 3] = motor;  // left

        // light bar (off when lights are disabled)
        if (bluetooth && needLightSetup) {
            output[start + 38] = 0x02;
            output[start + 41] = 0x02;
        }
        output[start + 1] |= 0x04;
        if (option("lights")) {
            uint8_t const gold[3] = { 255, 180, 0 };
            uint8_t const off[3] = { 0, 0, 0 };
            uint8_t const* shown = color;
            float level = option("light-progress") && PlayLayer::get() ? progressLevel : brightness;
            if (blinking) { shown = blinkOn ? gold : off; level = 1.f; }
            else if (flashing) { shown = flashColor; level = 1.f; }
            for (int i = 0; i < 3; ++i) {
                output[start + 44 + i] = static_cast<uint8_t>(shown[i] * level);
            }
        }

        // 5 player LEDs
        output[start + 1] |= 0x10;
        output[start + 43] = leds;

        // route USB audio to the controller speaker
        if (!bluetooth && (option("sounds") || option("all-audio"))) {
            output[start] |= 0xA0;       // volume and audio path
            output[start + 1] |= 0x80;   // speaker gain
            output[start + 5] = 0x64;
            output[start + 7] = 0x30;
            output[start + 37] = 0x02;
        }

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
        changed = needLightSetup = false;
    }

    // --- On-screen pointer for menus ---
    CCDrawNode* dot = nullptr;
    POINT lastPoint{};
    float restX = 0.f;
    float restY = 0.f;

    void showMouse(bool visible) {
        if (auto view = CCEGLView::get()) view->showCursor(visible);
    }

    void stopDot() {
        if (!dotActive) return;
        dotActive = false;
        if (dot) dot->setVisible(false);
        // during gameplay the game controls mouse visibility
        if (inMenu()) showMouse(true);
    }

    void moveCursor(float dt) {
        float dx = touchDX, dy = touchDY;
        touchDX = touchDY = 0.f;
        if (!inMenu()) {
            if (dot) dot->setVisible(false);
            dotActive = false;
            return;
        }
        HWND window = GetForegroundWindow();
        POINT point;
        RECT area;
        if (!GetCursorPos(&point) || !GetClientRect(window, &area)) return;
        if (area.right <= 0 || area.bottom <= 0) return;

        bool moving = stickX != 0.f || stickY != 0.f ||
            dx > 0.003f || dx < -0.003f || dy > 0.003f || dy < -0.003f;
        if (!dotActive) {
            if (!moving) return;
            dotActive = true;
        }
        // moving the real mouse restores it
        else if (point.x != lastPoint.x || point.y != lastPoint.y) {
            stopDot();
            return;
        }

        // keep sub-pixel remainders for smooth movement
        float const speed = area.bottom * 1.1f;
        restX += stickX * speed * dt + dx * area.right * 1.2f;
        restY += stickY * speed * dt + dy * area.bottom * 1.2f;
        int stepX = static_cast<int>(restX);
        int stepY = static_cast<int>(restY);
        restX -= stepX;
        restY -= stepY;

        // keep the pointer inside the game window
        ScreenToClient(window, &point);
        point.x += stepX;
        point.y += stepY;
        if (point.x < 0) point.x = 0;
        if (point.y < 0) point.y = 0;
        if (point.x >= area.right) point.x = area.right - 1;
        if (point.y >= area.bottom) point.y = area.bottom - 1;
        float fx = static_cast<float>(point.x) / area.right;
        float fy = static_cast<float>(point.y) / area.bottom;

        // the hidden system cursor follows the pointer so clicks land there
        ClientToScreen(window, &point);
        SetCursorPos(point.x, point.y);
        GetCursorPos(&lastPoint);
        showMouse(false);

        if (!dot) {
            dot = CCDrawNode::create();
            dot->setZOrder(10000);
            OverlayManager::get()->addChild(dot);
            // white circle with black border; clicks come from its center
            dot->drawCircle(
                CCPoint{ 0.f, 0.f }, 4.f, ccColor4F{ 1.f, 1.f, 1.f, 1.f },
                1.f, ccColor4F{ 0.f, 0.f, 0.f, 1.f }, 32
            );
        }
        auto size = CCDirector::get()->getWinSize();
        dot->setPosition({ fx * size.width, (1.f - fy) * size.height });
        dot->setVisible(true);
    }

    // --- Controller speaker (USB only) ---
    HWAVEOUT speaker = nullptr;
    WAVEHDR header{};
    std::vector<char> deathSound;
    std::vector<char> completeSound;

    bool loadSound(std::vector<char>& sound, char const* name) {
        if (!sound.empty()) return true;
        auto result = geode::utils::file::readBinary(Mod::get()->getResourcesDir() / name);
        if (result.isErr()) return false;
        auto bytes = result.unwrap();
        size_t pos = 12;
        while (pos + 8 <= bytes.size()) {
            uint32_t size = 0;
            std::memcpy(&size, bytes.data() + pos + 4, 4);
            if (size > bytes.size() - pos - 8) break;
            if (std::memcmp(bytes.data() + pos, "data", 4) == 0) {
                sound.assign(bytes.begin() + pos + 8, bytes.begin() + pos + 8 + size);
                return !sound.empty();
            }
            pos += 8 + size + (size & 1);
        }
        return false;
    }

    UINT findSpeaker() {
        for (UINT i = 0; i < waveOutGetNumDevs(); ++i) {
            WAVEOUTCAPSW caps{};
            if (waveOutGetDevCapsW(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR) continue;
            if (std::wcsstr(caps.szPname, L"Wireless C") || std::wcsstr(caps.szPname, L"DualSense")) return i;
        }
        return WAVE_MAPPER;
    }

    void stopSound() {
        if (!speaker) return;
        waveOutReset(speaker);
        waveOutUnprepareHeader(speaker, &header, sizeof(header));
        waveOutClose(speaker);
        speaker = nullptr;
    }

    void playSound(std::vector<char>& sound, char const* name) {
        if (device == INVALID_HANDLE_VALUE || bluetooth) return;
        // stop the previous sound first, it uses this buffer
        stopSound();
        // with all audio routed, the game's own effect already plays on the controller
        if (option("all-audio") || !option("sounds") || !loadSound(sound, name)) return;
        UINT id = findSpeaker();
        if (id == WAVE_MAPPER) {
            log::warn("DualSense speaker not found");
            return;
        }
        WAVEFORMATEX format{};
        format.wFormatTag = WAVE_FORMAT_PCM;
        format.nChannels = 2;
        format.nSamplesPerSec = 48000;
        format.wBitsPerSample = 16;
        format.nBlockAlign = 4;
        format.nAvgBytesPerSec = 192000;
        if (waveOutOpen(&speaker, id, &format, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
            speaker = nullptr;
            return;
        }
        header = {};
        header.lpData = sound.data();
        header.dwBufferLength = static_cast<DWORD>(sound.size());
        waveOutPrepareHeader(speaker, &header, sizeof(header));
        waveOutWrite(speaker, &header, sizeof(header));
        changed = true;
    }

    // --- Optional: send all game audio to the controller (USB only) ---
    int previousDriver = 0;

    int findController(FMOD::System* system) {
        int count = 0;
        if (system->getNumDrivers(&count) != FMOD_OK) return -1;
        for (int i = 0; i < count; ++i) {
            char name[256] = {};
            if (system->getDriverInfo(i, name, sizeof(name), nullptr, nullptr, nullptr, nullptr) != FMOD_OK) continue;
            std::string_view text(name);
            if (text.find("Wireless Controller") != std::string_view::npos ||
                text.find("DualSense") != std::string_view::npos) return i;
        }
        return -1;
    }

    // checked once a second, so it also recovers after unplugging the controller
    void routeGameAudio() {
        static Clock::time_point next{};
        if (Clock::now() < next) return;
        next = Clock::now() + std::chrono::seconds(1);

        auto engine = FMODAudioEngine::sharedEngine();
        if (!engine || !engine->m_system) return;
        auto system = engine->m_system;

        bool wanted = option("all-audio") && device != INVALID_HANDLE_VALUE && !bluetooth;
        int target = wanted ? findController(system) : -1;
        int current = 0;
        if (system->getDriver(&current) != FMOD_OK) return;

        if (target >= 0) {
            if (current != target) {
                if (!routed) previousDriver = current;
                if (system->setDriver(target) != FMOD_OK) return;
            }
            routed = true;
        }
        else if (routed) {
            if (system->setDriver(previousDriver) != FMOD_OK) system->setDriver(0);
            routed = false;
        }
    }

    // --- Most common screen color ---
    void sampleScreen() {
        static Clock::time_point next{};
        if (device == INVALID_HANDLE_VALUE || Clock::now() < next) return;
        if (!Mod::get()->getSettingValue<bool>("lights")) return;
        next = Clock::now() + std::chrono::milliseconds(200);

        // yellow outside levels so you can tell the mod is running
        if (!PlayLayer::get()) {
            uint8_t const yellow[3] = { 255, 200, 0 };
            if (std::memcmp(color, yellow, 3) != 0) {
                std::memcpy(color, yellow, 3);
                changed = true;
            }
            return;
        }

        GLint view[4] = {};
        glGetIntegerv(GL_VIEWPORT, view);
        int width = view[2], height = view[3];
        if (width < 32 || height < 32) return;

        // only 8 rows are read to protect FPS
        static std::vector<uint8_t> row;
        static std::vector<uint32_t> count, red, green, blue;
        row.resize(static_cast<size_t>(width) * 4);
        count.assign(512, 0);
        red.assign(512, 0);
        green.assign(512, 0);
        blue.assign(512, 0);
        for (int line = 0; line < 8; ++line) {
            int y = view[1] + height * (2 * line + 1) / 16;
            glReadPixels(view[0], y, width, 1, GL_RGBA, GL_UNSIGNED_BYTE, row.data());
            for (int x = 0; x < width; x += 4) {
                uint8_t const* p = row.data() + x * 4;
                // the LED cannot show black
                if (p[0] < 32 && p[1] < 32 && p[2] < 32) continue;
                int bin = (p[0] >> 5) * 64 + (p[1] >> 5) * 8 + (p[2] >> 5);
                ++count[bin];
                red[bin] += p[0];
                green[bin] += p[1];
                blue[bin] += p[2];
            }
        }

        int best = 0;
        for (int i = 1; i < 512; ++i) if (count[i] > count[best]) best = i;
        uint32_t rgb[3] = { 0, 0, 0 };
        if (count[best] > 0) {
            rgb[0] = red[best] / count[best];
            rgb[1] = green[best] / count[best];
            rgb[2] = blue[best] / count[best];
        }
        // boost brightness so it is visible
        uint32_t top = rgb[0] > rgb[1] ? rgb[0] : rgb[1];
        if (rgb[2] > top) top = rgb[2];
        for (int i = 0; i < 3; ++i) {
            uint8_t value = top ? static_cast<uint8_t>(rgb[i] * 255 / top) : 0;
            if (value != color[i]) {
                color[i] = value;
                changed = true;
            }
        }
    }

    // gold for an official (secret) coin, silver-white for a user coin
    void addCoin(GameObject* object) {
        if (!object) return;
        bool golden = object->m_objectType == GameObjectType::SecretCoin;
        if (!golden && object->m_objectType != GameObjectType::UserCoin) return;
        // the game may report the same pickup through more than one function
        if (std::find(coins.begin(), coins.end(), object) != coins.end()) return;
        coins.push_back(object);
        log::info("{} coin picked up ({} this attempt)", golden ? "Gold" : "Silver", coins.size());
        if (golden) flash(255, 190, 0, 600, true);
        else flash(200, 220, 255, 600, true);
        changed = true;
    }

    void updateLights() {
        // resend periodically to apply setting changes
        static Clock::time_point refresh{};
        if (Clock::now() >= refresh) {
            refresh = Clock::now() + std::chrono::milliseconds(500);
            changed = true;
        }
        if (blinking) {
            auto now = Clock::now();
            if (now >= blinkEnd) {
                blinking = false;
                changed = true;
            }
            else {
                auto left = std::chrono::duration_cast<std::chrono::milliseconds>(blinkEnd - now).count();
                bool on = (left / 150) % 2 == 0;
                if (on != blinkOn) {
                    blinkOn = on;
                    changed = true;
                }
            }
        }
        if (flashing && Clock::now() >= flashEnd) {
            flashing = false;
            changed = true;
        }
        uint8_t mask = 0;
        auto layer = PlayLayer::get();
        if (!layer) coins.clear();

        float percent = layer ? layer->getCurrentPercent() : 0.f;
        if (percent > 100.f) percent = 100.f;

        // the bar has a single color zone, so progress is shown as brightness
        float wanted = layer && !layer->m_isPlatformer ? 0.05f + 0.95f * percent / 100.f : 1.f;
        if (wanted - progressLevel > 0.01f || progressLevel - wanted > 0.01f) {
            progressLevel = wanted;
            changed = true;
        }

        if (option("lights") && layer) {
            if (option("led-coins")) {
                // 1, 2 or 3 dots, centered like Sony's player patterns
                uint8_t const dots[4] = { 0x00, 0x04, 0x0A, 0x15 };
                mask = dots[coins.size() > 3 ? 3 : coins.size()];
            }
            else if (option("led-progress") && !layer->m_isPlatformer) {
                int lights = static_cast<int>(percent / 20.f);
                if (lights > 0) mask = static_cast<uint8_t>((1 << lights) - 1);
            }
        }
        if (mask != leds) {
            leds = mask;
            changed = true;
        }
    }

    void update(float dt) {
        if (!readEvent) {
            readEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            writeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        }
        routeGameAudio();
        if (hasXInput()) {
            if (device != INVALID_HANDLE_VALUE) close();
            return;
        }
        if (device == INVALID_HANDLE_VALUE) search();
        if (device == INVALID_HANDLE_VALUE) return;
        if (!gameFocused()) {
            releaseAll();
            stopDot();
            wantedRumble = 0.f;
            writeOutput();
            return;
        }
        read();
        moveCursor(dt);
        osk::update(pointerPosition());
        updateLights();
        writeOutput();
    }
}

namespace rumble {
    using Clock = std::chrono::steady_clock;

    Clock::time_point endTime;
    float currentPower = 0.f;
    bool active = false;

    void send(float power) {
        pad::wantedRumble = power;
        pad::writeOutput();

        if (!pad::hasXInput()) return;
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
        if (!Mod::get()->getSettingValue<bool>("rumble")) return;
        power *= static_cast<float>(Mod::get()->getSettingValue<double>("rumble-strength"));
        if (power <= 0.f) return;
        // a weak rumble never interrupts a stronger one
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

    void test() {
        if (!enabled("rumble")) {
            Notification::create("Enable rumble and press Apply", NotificationIcon::Warning)->show();
            return;
        }
        if (pad::device == INVALID_HANDLE_VALUE && !pad::hasXInput()) {
            Notification::create("No controller connected", NotificationIcon::Error)->show();
            return;
        }
        active = false;
        play(0.8f, 400);
    }

    // music-synced lights and rumble
    void music(float dt) {
        auto engine = FMODAudioEngine::sharedEngine();
        if (!engine || !PlayLayer::get() || pad::inMenu()) {
            pad::brightness = 1.f;
            return;
        }
        if (!engine->m_metering) engine->enableMetering();
        float level = engine->getMeteringValue();
        if (level < 0.f) level = 0.f;

        // relative to the recent peak, so any volume works
        pad::musicPeak -= dt * 0.15f;
        if (level > pad::musicPeak) pad::musicPeak = level;
        if (pad::musicPeak < 0.05f) pad::musicPeak = 0.05f;
        float part = level / pad::musicPeak;

        float wanted = enabled("light-music") ? 0.1f + 0.9f * part * part * part : 1.f;
        if (wanted - pad::brightness > 0.03f || pad::brightness - wanted > 0.03f) {
            pad::brightness = wanted;
            pad::changed = true;
        }

        static Clock::time_point nextBeat{};
        bool beat = level > 0.1f && level > pad::musicAverage * 1.25f;
        float blend = dt * 3.f;
        pad::musicAverage += (level - pad::musicAverage) * (blend < 1.f ? blend : 1.f);
        auto layer = PlayLayer::get();
        bool alive = layer->m_player1 && !layer->m_player1->m_isDead;
        if (beat && alive && enabled("rumble-music") && Clock::now() >= nextBeat) {
            nextBeat = Clock::now() + std::chrono::milliseconds(200);
            play(0.18f, 60);
        }
    }

    // ship, wave and swing hum while Cross is held
    void holdByMode() {
        auto layer = PlayLayer::get();
        if (!layer || pad::inMenu() || !(pad::jumping[pad::Cross] || pad::jumping[pad::Circle] ||
            pad::jumping[pad::Square] || pad::jumping[pad::Triangle]) || !enabled("rumble-modes")) return;
        auto player = layer->m_player1;
        if (!player || player->m_isDead) return;
        if (player->m_isDart) play(0.22f, 60);
        else if (player->m_isShip) play(0.14f, 60);
        else if (player->m_isSwing) play(0.12f, 60);
    }

    float jumpPower(PlayerObject* player) {
        if (!enabled("rumble-modes")) return 0.25f;
        if (player->m_isSpider) return 0.5f;
        if (player->m_isRobot) return 0.4f;
        if (player->m_isBall) return 0.35f;
        if (player->m_isBird) return 0.3f;
        return 0.25f;
    }
}

class $modify(CCEGLView) {
    void swapBuffers() {
        pad::sampleScreen();
        CCEGLView::swapBuffers();
    }
};

class $modify(GJBaseGameLayer) {
    void pickupItem(EffectGameObject* object) {
        if (PlayLayer::get()) pad::addCoin(object);
        GJBaseGameLayer::pickupItem(object);
    }

    void destroyObject(GameObject* object) {
        if (PlayLayer::get()) pad::addCoin(object);
        GJBaseGameLayer::destroyObject(object);
    }
};

class $modify(PS5PauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();

        auto sprite = CircleButtonSprite::createWithSprite(
            "button.png"_spr, 1.f, CircleBaseColor::Blue, CircleBaseSize::Medium
        );
        if (!sprite) return;
        auto button = CCMenuItemSpriteExtra::create(
            sprite, this, menu_selector(PS5PauseLayer::onPS5Settings)
        );
        auto menu = CCMenu::create();
        menu->setID("ps5-settings-menu"_spr);
        menu->addChild(button);
        menu->setPosition({ 35.f, 35.f });
        this->addChild(menu, 10);
    }

    void onPS5Settings(CCObject*) {
        openSettingsPopup(Mod::get());
    }
};

class $modify(CCTextInputNode) {
    void onClickTrackNode(bool selected) {
        CCTextInputNode::onClickTrackNode(selected);
        // only a click made with the controller opens the keyboard
        bool fromController = pad::Clock::now() - pad::lastClick < std::chrono::milliseconds(500);
        if (selected && fromController) osk::open(this);
        else if (!selected && osk::input == this) osk::close();
    }
};

class $modify(CCScheduler) {
    void update(float dt) {
        CCScheduler::update(dt);
        rumble::update();
        // dt may be time-scaled, so clamp it
        pad::update(dt < 0.05f ? dt : 0.05f);
        rumble::holdByMode();
        rumble::music(dt < 0.05f ? dt : 0.05f);
    }
};

class $modify(PlayerObject) {
    void incrementJumps() {
        PlayerObject::incrementJumps();
        if (rumble::isLevelPlayer(this) && rumble::enabled("rumble-jump")) {
            rumble::play(rumble::jumpPower(this), 50);
        }
    }

    void ringJump(RingObject* object, bool skipCheck) {
        bool before = m_ringJumpedSincePress;
        PlayerObject::ringJump(object, skipCheck);
        if (!before && m_ringJumpedSincePress &&
            rumble::isLevelPlayer(this) && rumble::enabled("rumble-orbs")) {
            rumble::play(0.45f, 80);
        }
    }

    void bumpPlayer(float bumpMod, int objectType, bool noEffects, GameObject* object) {
        PlayerObject::bumpPlayer(bumpMod, objectType, noEffects, object);
        if (rumble::isLevelPlayer(this) && rumble::enabled("rumble-orbs")) {
            rumble::play(0.5f, 90);
        }
    }

    void playerDestroyed(bool noEffects) {
        PlayerObject::playerDestroyed(noEffects);
        // both players die together in dual mode: play once
        auto layer = PlayLayer::get();
        if (layer && this == layer->m_player1) {
            pad::flash(255, 0, 0, 700);
            pad::playSound(pad::deathSound, "death.wav");
        }
        if (rumble::isLevelPlayer(this) && rumble::enabled("rumble-death")) {
            rumble::play(1.f, 300);
        }
    }
};

$execute {
    geode::ButtonSettingPressedEventV3(Mod::get(), "rumble-test").listen([](std::string_view) {
        rumble::test();
    }).leak();
}

class $modify(PlayLayer) {
    void resetLevel() {
        pad::coins.clear();
        PlayLayer::resetLevel();
    }

    void showNewBest(bool newReward, int orbs, int diamonds, bool demonKey, bool noRetry, bool noTitle) {
        PlayLayer::showNewBest(newReward, orbs, diamonds, demonKey, noRetry, noTitle);
        pad::blink(2500);
    }

    void levelComplete() {
        PlayLayer::levelComplete();
        pad::flash(0, 255, 0, 3000);
        pad::playSound(pad::completeSound, "complete.wav");
        if (rumble::enabled("rumble-complete")) {
            rumble::play(0.8f, 800);
        }
    }
};
