#pragma once

#include <Geode/Geode.hpp>
#include <string>
#include <vector>

// On-screen keyboard for the game's text fields, driven by the controller pointer
namespace osk {
    using namespace geode::prelude;

    struct Key {
        CCRect area;
        std::string action;
        CCDrawNode* background;
    };

    inline Ref<CCTextInputNode> input;
    inline Ref<CCNode> panel;
    inline std::vector<Key> keys;
    inline bool shift = false;
    inline bool symbols = false;
    inline int hovered = -1;

    inline bool isOpen() {
        return input && panel;
    }

    inline void paint(Key const& key, bool highlight) {
        CCPoint corners[4] = {
            { key.area.getMinX(), key.area.getMinY() },
            { key.area.getMaxX(), key.area.getMinY() },
            { key.area.getMaxX(), key.area.getMaxY() },
            { key.area.getMinX(), key.area.getMaxY() }
        };
        ccColor4F fill = highlight
            ? ccColor4F{ 0.15f, 0.45f, 0.95f, 1.f }
            : ccColor4F{ 0.18f, 0.18f, 0.22f, 1.f };
        key.background->clear();
        key.background->drawPolygon(corners, 4, fill, 0.5f, ccColor4F{ 1.f, 1.f, 1.f, 0.6f });
    }

    inline void removePanel() {
        if (panel) panel->removeFromParent();
        panel = nullptr;
        keys.clear();
        hovered = -1;
    }

    inline void close() {
        removePanel();
        input = nullptr;
    }

    // the comment popup owning this field, if there is one
    inline ShareCommentLayer* commentLayer() {
        for (CCNode* node = input; node; node = node->getParent()) {
            if (auto layer = typeinfo_cast<ShareCommentLayer*>(node)) return layer;
        }
        return nullptr;
    }

    inline bool allowed(char letter) {
        std::string const& filter = input->m_allowedChars;
        return filter.empty() || filter.find(letter) != std::string::npos;
    }

    inline void addKey(std::string const& label, std::string const& action, CCRect const& area) {
        auto background = CCDrawNode::create();
        panel->addChild(background);
        auto text = CCLabelBMFont::create(label.c_str(), "bigFont.fnt");
        text->limitLabelWidth(area.size.width - 4.f, 0.45f, 0.1f);
        text->setPosition({ area.getMidX(), area.getMidY() });
        panel->addChild(text, 1);
        keys.push_back({ area, action, background });
        paint(keys.back(), false);
    }

    inline void build() {
        removePanel();
        panel = CCNode::create();
        panel->setZOrder(9000);
        OverlayManager::get()->addChild(panel);

        std::vector<std::string> rows = symbols
            ? std::vector<std::string>{ "1234567890", "-_=+/\\|<>", "!?@#$%^&*()", ".,:;'\"[]{}~`" }
            : std::vector<std::string>{ "1234567890", "qwertyuiop", "asdfghjkl", "zxcvbnm,.?" };

        auto screen = CCDirector::get()->getWinSize();
        float const keyWidth = 30.f;
        float const keyHeight = 22.f;
        float const gap = 2.f;
        float const height = 5 * (keyHeight + gap);

        // stay out of the way of the field being edited
        auto field = input->convertToWorldSpace(CCPointZero);
        float bottom = field.y < screen.height / 2 ? screen.height - height - 4.f : 4.f;
        float y = bottom + height - keyHeight;

        for (auto const& row : rows) {
            std::string visible;
            for (char letter : row) {
                if (!symbols && shift && letter >= 'a' && letter <= 'z') letter -= 32;
                if (allowed(letter)) visible += letter;
            }
            if (visible.empty()) continue;
            float x = (screen.width - visible.size() * (keyWidth + gap)) / 2;
            for (char letter : visible) {
                std::string text(1, letter);
                addKey(text, text, { x, y, keyWidth, keyHeight });
                x += keyWidth + gap;
            }
            y -= keyHeight + gap;
        }

        std::vector<std::pair<std::string, std::string>> bar;
        bar.push_back({ "Shift", "shift" });
        bar.push_back({ symbols ? "ABC" : "#+=", "page" });
        if (allowed(' ')) bar.push_back({ "Space", "space" });
        bar.push_back({ "Del", "delete" });
        auto comment = commentLayer();
        if (comment && comment->m_allowEmotes && comment->m_emotesButton) {
            bar.push_back({ "Emoji", "emoji" });
        }
        bar.push_back({ "OK", "ok" });

        float const wide = 52.f;
        float x = (screen.width - bar.size() * (wide + gap)) / 2;
        for (auto const& [label, action] : bar) {
            addKey(label, action, { x, y, wide, keyHeight });
            x += wide + gap;
        }
    }

    inline void open(CCTextInputNode* node) {
        input = node;
        shift = symbols = false;
        build();
    }

    inline void finish() {
        if (input && input->m_textField) input->m_textField->detachWithIME();
        close();
    }

    // typing goes through the game's own input path, so its filters and limits apply
    inline void type(std::string const& text) {
        CCIMEDispatcher::sharedDispatcher()->dispatchInsertText(
            text.c_str(), static_cast<int>(text.size()), KEY_None
        );
    }

    inline void erase() {
        CCIMEDispatcher::sharedDispatcher()->dispatchDeleteBackward();
    }

    inline int keyAt(CCPoint point) {
        for (size_t i = 0; i < keys.size(); ++i) {
            if (keys[i].area.containsPoint(point)) return static_cast<int>(i);
        }
        return -1;
    }

    // returns false when the point is not on the keyboard
    inline bool press(CCPoint point) {
        int index = keyAt(point);
        if (index < 0) return false;
        std::string const action = keys[index].action;
        if (action == "shift") {
            shift = !shift;
            build();
        }
        else if (action == "page") {
            symbols = !symbols;
            build();
        }
        else if (action == "space") type(" ");
        else if (action == "delete") erase();
        else if (action == "ok") finish();
        else if (action == "emoji") {
            auto layer = commentLayer();
            finish();
            // opens the game's own emoji picker
            if (layer) layer->onEmotes(layer->m_emotesButton);
        }
        else type(action);
        return true;
    }

    inline void update(CCPoint pointer) {
        if (!input) return;
        if (!input->isRunning()) {
            close();
            return;
        }
        int index = keyAt(pointer);
        if (index == hovered) return;
        if (hovered >= 0) paint(keys[hovered], false);
        if (index >= 0) paint(keys[index], true);
        hovered = index;
    }
}
