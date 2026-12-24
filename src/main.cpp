#include <Geode/Geode.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/CCTouchDispatcher.hpp>
#if __has_include(<Geode/ui/Label.hpp>)
    #include <Geode/ui/Label.hpp>
    #define ICT_HAS_GEODE_LABEL
#endif

#ifdef GEODE_IS_WINDOWS
    #include <Windows.h>
#endif

using namespace geode::prelude;

namespace {

struct Glyph { CCRect rect; size_t begin, end; };
struct TextItem { std::string str; CCRect box; std::vector<Glyph> glyphs; };
struct Ref2 { size_t text, glyph; int line; };

enum class Mode { Idle, Pending, Selecting, Button };

Mode s_state = Mode::Idle;
std::vector<TextItem> s_texts;
std::vector<Ref2> s_flat;          // glyphs in reading order
int s_anchor = -1, s_focus = -1;
bool s_showButton = false, s_dirty = true, s_cancelling = false, s_hover = false;
CCRect s_buttonRect, s_hoverRect;
CCPoint s_start;
size_t s_hitText = 0;
float s_held = 0.f, s_hoverTimer = 0.f;
CCTouch* s_touch = nullptr;
CCNode* s_overlay = nullptr;
CCScene* s_scene = nullptr;

bool enabled() {
    return Mod::get()->getSettingValue<bool>("enabled");
}

bool inGameplay() {
    auto pl = PlayLayer::get();
    return pl && !pl->m_isPaused;
}

CCRect toWorld(CCNode* node, CCRect const& r) {
    auto a = node->convertToWorldSpace(ccp(r.getMinX(), r.getMinY()));
    auto b = node->convertToWorldSpace(ccp(r.getMaxX(), r.getMaxY()));
    return CCRect(std::min(a.x, b.x), std::min(a.y, b.y), std::abs(b.x - a.x), std::abs(b.y - a.y));
}

// byte offset where each UTF-8 codepoint starts, plus the end of the string
std::vector<size_t> codepoints(std::string const& s) {
    std::vector<size_t> out;
    for (size_t i = 0; i < s.size(); ++i)
        if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) out.push_back(i);
    out.push_back(s.size());
    return out;
}

void readBMFont(CCLabelBMFont* label, TextItem& t) {
    auto cp = codepoints(t.str);
    // child tags are UTF-16 indices
    std::vector<std::pair<size_t, size_t>> units;
    for (size_t i = 0; i + 1 < cp.size(); ++i) {
        units.push_back({cp[i], cp[i + 1]});
        if (static_cast<unsigned char>(t.str[cp[i]]) >= 0xF0) units.push_back({cp[i], cp[i + 1]});
    }
    auto children = label->getChildren();
    if (!children) return;
    std::map<size_t, CCNode*> byTag;
    for (unsigned int i = 0; i < children->count(); ++i) {
        auto c = static_cast<CCNode*>(children->objectAtIndex(i));
        auto tag = c->getTag();
        if (c->isVisible() && tag >= 0 && static_cast<size_t>(tag) < units.size()) byTag[tag] = c;
    }
    for (auto& [tag, c] : byTag) {
        auto r = c->boundingBox();
        if (r.size.width <= 0.f) continue;
        t.glyphs.push_back({toWorld(label, r), units[tag].first, units[tag].second});
    }
}

#ifdef ICT_HAS_GEODE_LABEL
template <class L>
void readGeodeLabel(L* label, TextItem& t) {
    if constexpr (requires { label->getGlyphInfos(); }) {
        auto cp = codepoints(t.str);
        for (auto const& g : label->getGlyphInfos()) {
            size_t a = g.stringIndex, b = a + g.stringLength;
            if (b < cp.size()) t.glyphs.push_back({toWorld(label, g.bounds), cp[a], cp[b]});
        }
    }
}
#endif

void addText(CCNode* node) {
    TextItem t;
    auto size = node->getContentSize();
    CCLabelBMFont* bm = typeinfo_cast<CCLabelBMFont*>(node);
    CCLabelTTF* ttf = typeinfo_cast<CCLabelTTF*>(node);
#ifdef ICT_HAS_GEODE_LABEL
    auto gl = typeinfo_cast<geode::Label*>(node);
    if (gl) {
        auto text = gl->getText();
        t.str.assign(text.data(), text.size());
    }
#endif
    if (bm && bm->getString()) t.str = bm->getString();
    if (ttf && ttf->getString()) t.str = ttf->getString();
    if (t.str.empty() || size.width <= 0.f || size.height <= 0.f) return;
    if (auto rgba = typeinfo_cast<CCRGBAProtocol*>(node); rgba && rgba->getOpacity() == 0) return;

    t.box = toWorld(node, CCRect(0.f, 0.f, size.width, size.height));
    auto win = CCDirector::get()->getWinSize();
    if (!t.box.intersectsRect(CCRect(0.f, 0.f, win.width, win.height))) return;

    if (bm) readBMFont(bm, t);
#ifdef ICT_HAS_GEODE_LABEL
    else if (gl) readGeodeLabel(gl, t);
#endif
    else if (ttf) {
        // TTF labels have no per-letter nodes: split the width evenly
        auto cp = codepoints(t.str);
        float w = size.width / std::max<size_t>(1, cp.size() - 1);
        for (size_t i = 0; i + 1 < cp.size(); ++i)
            t.glyphs.push_back({toWorld(node, CCRect(i * w, 0.f, w, size.height)), cp[i], cp[i + 1]});
    }
    // fallback: the whole label is one selectable piece
    if (t.glyphs.empty()) t.glyphs.push_back({t.box, 0, t.str.size()});
    s_texts.push_back(std::move(t));
}

void walk(CCNode* node) {
    if (!node || !node->isVisible() || node == s_overlay) return;
    addText(node);
    auto children = node->getChildren();
    if (!children || typeinfo_cast<CCLabelBMFont*>(node)) return;
    for (unsigned int i = 0; i < children->count(); ++i)
        walk(static_cast<CCNode*>(children->objectAtIndex(i)));
}

void collect() {
    s_texts.clear();
    s_flat.clear();
    s_anchor = s_focus = -1;
    auto scene = CCDirector::get()->getRunningScene();
    if (!scene) return;
    auto children = scene->getChildren();
    if (!children) return;

    // ignore everything hidden behind the topmost popup
    unsigned int first = 0;
    for (unsigned int i = 0; i < children->count(); ++i) {
        auto c = static_cast<CCNode*>(children->objectAtIndex(i));
        if (c->isVisible() && (typeinfo_cast<FLAlertLayer*>(c) || typeinfo_cast<CCBlockLayer*>(c))) first = i;
    }
    for (unsigned int i = first; i < children->count(); ++i)
        walk(static_cast<CCNode*>(children->objectAtIndex(i)));

    // reading order: top to bottom, then left to right
    std::stable_sort(s_texts.begin(), s_texts.end(), [](TextItem const& a, TextItem const& b) {
        return a.box.getMidY() > b.box.getMidY();
    });
    int line = 0;
    for (size_t i = 0; i < s_texts.size();) {
        size_t j = i + 1;
        while (j < s_texts.size() &&
               s_texts[i].box.getMidY() - s_texts[j].box.getMidY() <
                   0.5f * std::min(s_texts[i].box.size.height, s_texts[j].box.size.height)) ++j;
        std::sort(s_texts.begin() + i, s_texts.begin() + j, [](TextItem const& a, TextItem const& b) {
            return a.box.getMinX() < b.box.getMinX();
        });
        for (; i < j; ++i)
            for (size_t g = 0; g < s_texts[i].glyphs.size(); ++g) s_flat.push_back({i, g, line});
        ++line;
    }
}

int textAt(CCPoint p) {
    int best = -1;
    float area = 1e12f;
    for (size_t i = 0; i < s_texts.size(); ++i) {
        auto const& b = s_texts[i].box;
        float a = b.size.width * b.size.height;
        if (b.containsPoint(p) && a <= area) { best = static_cast<int>(i); area = a; }
    }
    return best;
}

int nearest(CCPoint p) {
    int best = -1;
    float score = 1e12f;
    for (size_t i = 0; i < s_flat.size(); ++i) {
        auto const& r = s_texts[s_flat[i].text].glyphs[s_flat[i].glyph].rect;
        float dx = std::max({r.getMinX() - p.x, 0.f, p.x - r.getMaxX()});
        float dy = std::max({r.getMinY() - p.y, 0.f, p.y - r.getMaxY()});
        float d = dx + dy * 4.f + std::abs(r.getMidX() - p.x) * 0.001f;
        if (d < score) { score = d; best = static_cast<int>(i); }
    }
    return best;
}

void selectWholeText(size_t text) {
    s_anchor = s_focus = -1;
    for (size_t i = 0; i < s_flat.size(); ++i) {
        if (s_flat[i].text != text) continue;
        if (s_anchor < 0) s_anchor = static_cast<int>(i);
        s_focus = static_cast<int>(i);
    }
    s_dirty = true;
}

std::string selectedString() {
    std::string out;
    if (s_anchor < 0 || s_focus < 0) return out;
    int a = std::min(s_anchor, s_focus), b = std::max(s_anchor, s_focus);
    for (int i = a; i <= b; ++i) {
        auto const& cur = s_flat[i];
        auto const& t = s_texts[cur.text];
        auto const& g = t.glyphs[cur.glyph];
        if (i > a) {
            auto const& prev = s_flat[i - 1];
            if (prev.text == cur.text) {
                auto end = t.glyphs[prev.glyph].end;
                if (g.begin > end) out += t.str.substr(end, g.begin - end);  // spaces, new lines
            }
            else if (prev.line != cur.line) out += '\n';
            else out += ' ';
        }
        out += t.str.substr(g.begin, g.end - g.begin);
    }
    return out;
}

void clearSelection() {
    s_anchor = s_focus = -1;
    s_showButton = false;
    s_dirty = true;
}

void copySelection() {
    auto str = selectedString();
    if (str.empty()) return;
    bool ok = geode::utils::clipboard::write(str);
    clearSelection();
    Notification::create(ok ? "Copied!" : "Copy failed",
        ok ? NotificationIcon::Success : NotificationIcon::Error)->show();
}

void rect(CCDrawNode* draw, CCRect const& r, ccColor4F color) {
    CCPoint v[4] = {
        ccp(r.getMinX(), r.getMinY()), ccp(r.getMaxX(), r.getMinY()),
        ccp(r.getMaxX(), r.getMaxY()), ccp(r.getMinX(), r.getMaxY())
    };
    draw->drawPolygon(v, 4, color, 0.f, color);
}

void redraw() {
    auto scene = CCDirector::get()->getRunningScene();
    if (!scene) return;
    if (!s_overlay) {
        s_overlay = CCNode::create();
        s_overlay->retain();
    }
    if (s_overlay->getParent() != scene) {
        s_overlay->removeFromParentAndCleanup(false);
        scene->addChild(s_overlay, 100000);
        s_dirty = true;
    }
    if (!s_dirty) return;
    s_dirty = false;
    s_overlay->removeAllChildren();

    auto draw = CCDrawNode::create();
    draw->setBlendFunc({GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA});
    s_overlay->addChild(draw);

    if (s_hover && s_anchor < 0) rect(draw, s_hoverRect, {0.55f, 0.8f, 1.f, 0.25f});   // light blue
    if (s_anchor < 0 || s_focus < 0) return;

    CCRect bounds;
    int a = std::min(s_anchor, s_focus), b = std::max(s_anchor, s_focus);
    for (int i = a; i <= b; ++i) {
        auto const& r = s_texts[s_flat[i].text].glyphs[s_flat[i].glyph].rect;
        rect(draw, r, {0.1f, 0.4f, 1.f, 0.45f});                                        // strong blue
        if (i == a) bounds = r;
        float x = std::min(bounds.getMinX(), r.getMinX()), y = std::min(bounds.getMinY(), r.getMinY());
        float X = std::max(bounds.getMaxX(), r.getMaxX()), Y = std::max(bounds.getMaxY(), r.getMaxY());
        bounds = CCRect(x, y, X - x, Y - y);
    }
    if (!s_showButton) return;

    auto win = CCDirector::get()->getWinSize();
    float w = 60.f, h = 24.f;
    float x = std::clamp(bounds.getMidX() - w / 2, 2.f, win.width - w - 2.f);
    float y = bounds.getMinY() - h - 4.f;
    if (y < 2.f) y = std::min(bounds.getMaxY() + 4.f, win.height - h - 2.f);
    s_buttonRect = CCRect(x, y, w, h);
    rect(draw, s_buttonRect, {0.08f, 0.08f, 0.12f, 0.95f});
    auto label = CCLabelBMFont::create("Copy", "bigFont.fnt");
    label->setScale(0.45f);
    label->setPosition(ccp(x + w / 2, y + h / 2));
    s_overlay->addChild(label);
}

// Stop the game from treating this touch as a button press or scroll
void takeOver(CCPoint p, bool whole) {
    s_cancelling = true;
    auto set = CCSet::create();
    set->addObject(s_touch);
    CCDirector::get()->getTouchDispatcher()->touches(set, nullptr, CCTOUCHCANCELLED);
    s_cancelling = false;

    s_state = Mode::Selecting;
    s_hover = false;
    if (whole) selectWholeText(s_hitText);
    else {
        s_anchor = nearest(s_start);
        s_focus = nearest(p);
    }
    s_dirty = true;
}

void endGesture() {
    s_state = Mode::Idle;
    CC_SAFE_RELEASE_NULL(s_touch);
}

// returns true when the game must not receive this touch
bool handle(CCTouch* touch, unsigned int type) {
    auto p = touch->getLocation();

    if (type == CCTOUCHBEGAN) {
        if (s_touch || !enabled() || inGameplay()) return false;
        if (s_showButton && s_buttonRect.containsPoint(p)) {
            copySelection();
            s_state = Mode::Button;
        }
        else {
            clearSelection();
            collect();
            int hit = textAt(p);
            if (hit < 0) return false;
            s_hitText = hit;
            s_start = p;
            s_held = 0.f;
            s_state = Mode::Pending;
        }
        s_touch = touch;
        s_touch->retain();
        return s_state == Mode::Button;
    }

    if (touch != s_touch) return false;
    bool done = type == CCTOUCHENDED || type == CCTOUCHCANCELLED;

    if (s_state == Mode::Pending) {
        if (done) { endGesture(); return false; }
        float dx = std::abs(p.x - s_start.x), dy = std::abs(p.y - s_start.y);
#ifdef GEODE_IS_WINDOWS
        if (dx > 4.f && dx > dy) { takeOver(p, false); return true; }
        if (dy > 8.f) endGesture();   // vertical drag = scrolling
#else
        if (dx > 10.f || dy > 10.f) endGesture();   // swipe = scrolling
#endif
        return false;
    }

    if (s_state == Mode::Selecting) {
        if (type == CCTOUCHMOVED && ccpDistance(p, s_start) > 4.f) {
            s_anchor = nearest(s_start);
            s_focus = nearest(p);
            s_dirty = true;
        }
#ifndef GEODE_IS_WINDOWS
        if (done) { s_showButton = true; s_dirty = true; }
#endif
    }
    if (done) endGesture();
    return true;
}

#ifdef GEODE_IS_WINDOWS
void updateDesktop(float dt) {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    if (pid != GetCurrentProcessId()) return;

    static bool wasCopy = false, wasRight = false;
    bool copy = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState('C') & 0x8000);
    bool right = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
    auto mouse = geode::cocos::getMousePos();

    if (copy && !wasCopy && s_anchor >= 0) copySelection();
    if (right && !wasRight && s_state == Mode::Idle) {
        if (s_anchor < 0) {
            collect();
            if (int hit = textAt(mouse); hit >= 0) selectWholeText(hit);
        }
        if (s_anchor >= 0) { s_showButton = true; s_dirty = true; }
    }
    wasCopy = copy;
    wasRight = right;

    // hover highlight (never re-collect while a selection is on screen)
    s_hoverTimer += dt;
    if (s_hoverTimer >= 0.05f && s_state == Mode::Idle && s_anchor < 0) {
        s_hoverTimer = 0.f;
        collect();
        int hit = textAt(mouse);
        bool hover = hit >= 0;
        CCRect box = hover ? s_texts[hit].box : CCRect();
        if (hover != s_hover || !box.equals(s_hoverRect)) s_dirty = true;
        s_hover = hover;
        s_hoverRect = box;
    }
    if (s_hover || s_state == Mode::Selecting) SetCursor(LoadCursor(nullptr, IDC_IBEAM));
}
#endif

void tick(float dt) {
    auto scene = CCDirector::get()->getRunningScene();
    if (scene != s_scene) {
        s_scene = scene;
        s_hover = false;
        clearSelection();
    }
    if (!enabled() || inGameplay()) {
        if (s_anchor >= 0 || s_hover) {
            s_hover = false;
            clearSelection();
            redraw();
        }
        return;
    }
    if (s_state == Mode::Pending) {
        s_held += dt;
        if (s_held >= 0.4f) takeOver(s_start, true);
    }
#ifdef GEODE_IS_WINDOWS
    updateDesktop(dt);
#endif
    redraw();
}

} // namespace

class $modify(CCScheduler) {
    void update(float dt) {
        CCScheduler::update(dt);
        tick(dt);
    }
};

class $modify(CCTouchDispatcher) {
    void touches(CCSet* set, CCEvent* event, unsigned int type) {
        if (s_cancelling || !set) return CCTouchDispatcher::touches(set, event, type);

        auto rest = CCSet::create();
        bool consumed = false;
        for (auto it = set->begin(); it != set->end(); ++it) {
            auto touch = static_cast<CCTouch*>(*it);
            if (handle(touch, type)) consumed = true;
            else rest->addObject(touch);
        }
        if (!consumed) CCTouchDispatcher::touches(set, event, type);
        else if (rest->count()) CCTouchDispatcher::touches(rest, event, type);
    }
};
