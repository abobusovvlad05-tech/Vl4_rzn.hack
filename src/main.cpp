#include <Geode/Geode.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <fstream>
#include <functional>
#include <deque>

using namespace geode::prelude;

struct Input { int frame; bool down; };
static std::vector<Input> g_macro;
static size_t g_idx = 0;
static int g_frame = 0;
static bool g_inject = false;

static std::string macroMode() {
    return Mod::get()->getSettingValue<std::string>("macro_mode");
}

static std::filesystem::path macroPath(GJGameLevel* lvl) {
    auto name = std::hash<std::string>{}(std::string(lvl->m_levelName));
    return Mod::get()->getSaveDir() / fmt::format("{}_{}.macro", lvl->m_levelID.value(), name);
}

static void saveMacro(GJGameLevel* lvl) {
    std::ofstream f(macroPath(lvl));
    for (auto& i : g_macro) f << i.frame << ' ' << (i.down ? 1 : 0) << '\n';
}

static void loadMacro(GJGameLevel* lvl) {
    g_macro.clear();
    std::ifstream f(macroPath(lvl));
    int fr, d;
    while (f >> fr >> d) g_macro.push_back({fr, d != 0});
}

static void injectButton(PlayLayer* pl, bool down) {
    g_inject = true;
    pl->handleButton(down, 1, true);
    g_inject = false;
}

constexpr int SEG = 3;
constexpr size_t MAX_DEPTH = 600;

struct Node {
    CheckpointObject* cp;
    int frame;
    bool prevHold;
    bool curHold;
    int tried;
};

static std::deque<Node> g_stack;
static std::vector<bool> g_committed;
static bool g_solving = false;
static bool g_solverInit = false;
static bool g_died = false;
static bool g_held = false;
static int g_segEnd = 0;

static void solverClear() {
    for (auto& n : g_stack) n.cp->release();
    g_stack.clear();
    g_committed.clear();
}

static void buildMacro() {
    g_macro.clear();
    std::vector<bool> holds = g_committed;
    for (auto& n : g_stack) holds.push_back(n.curHold);
    bool cur = false;
    for (size_t i = 0; i < holds.size(); i++) {
        if (holds[i] != cur) {
            g_macro.push_back({static_cast<int>(i) * SEG, holds[i]});
            cur = holds[i];
        }
    }
}

static void tryNode(PlayLayer* pl, bool load) {
    for (;;) {
        if (g_stack.empty()) {
            g_solving = false;
            Notification::create("Solver is stuck (level not passable this way)", NotificationIcon::Error)->show();
            return;
        }
        Node& n = g_stack.back();
        if (load) pl->loadFromCheckpoint(n.cp);
        g_frame = n.frame;
        g_held = n.prevHold;

        if (n.tried >= 2) {
            n.cp->release();
            g_stack.pop_back();
            load = true;
            continue;
        }

        bool want = (n.tried == 0) ? n.prevHold : !n.prevHold;
        n.tried++;
        n.curHold = want;
        if (want != g_held) {
            injectButton(pl, want);
            g_held = want;
        }
        g_segEnd = n.frame + SEG;
        return;
    }
}

static CheckpointObject* makeCheckpoint(PlayLayer* pl) {
    auto cp = CheckpointObject::create();
    pl->storeCheckpoint(cp);
    cp->retain();
    return cp;
}

static void solverStart(PlayLayer* pl) {
    solverClear();
    g_died = false;
    g_held = false;
    g_frame = 0;
    g_solving = true;
    g_stack.push_back({makeCheckpoint(pl), 0, false, false, 0});
    tryNode(pl, false);
}

static void commitSegment(PlayLayer* pl) {
    bool hold = g_stack.back().curHold;
    g_stack.push_back({makeCheckpoint(pl), g_frame, hold, hold, 0});
    if (g_stack.size() > MAX_DEPTH) {
        g_committed.push_back(g_stack.front().curHold);
        g_stack.front().cp->release();
        g_stack.pop_front();
    }
    tryNode(pl, false);
}

class $modify(MyMenu, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;

        auto spr = ButtonSprite::create("Hacks");
        auto btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(MyMenu::onHacks));
        auto menu = CCMenu::create();
        menu->addChild(btn);
        auto win = CCDirector::get()->getWinSize();
        menu->setPosition({win.width - 60.f, win.height - 25.f});
        this->addChild(menu);
        return true;
    }

    void onHacks(CCObject*) {
        openSettingsPopup(Mod::get());
    }
};

class $modify(CCScheduler) {
    void update(float dt) {
        auto speed = static_cast<float>(Mod::get()->getSettingValue<double>("speed"));
        CCScheduler::update(dt * speed);
    }
};

class $modify(MyPlay, PlayLayer) {
    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();
        loadMacro(m_level);
        g_idx = 0;
        g_frame = 0;
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        g_idx = 0;
        g_frame = 0;
        auto mode = macroMode();
        if (mode == "Record") g_macro.clear();
        if (mode == "AutoSolve") {
            g_solving = true;
            g_solverInit = true;
        }
    }

    void destroyPlayer(PlayerObject* player, GameObject* obj) {
        if (macroMode() == "AutoSolve" && g_solving) {
            g_died = true;
            return;
        }
        if (Mod::get()->getSettingValue<bool>("noclip") && obj != m_anticheatSpike) return;
        PlayLayer::destroyPlayer(player, obj);
    }

    void levelComplete() {
        auto mode = macroMode();
        if (mode == "Record") saveMacro(m_level);
        if (mode == "AutoSolve" && g_solving) {
            buildMacro();
            saveMacro(m_level);
            g_solving = false;
            solverClear();
            Notification::create("Level solved! Macro saved. Switch to Play to watch it.", NotificationIcon::Success)->show();
        }
        PlayLayer::levelComplete();
    }
};

class $modify(MyBase, GJBaseGameLayer) {
    void processCommands(float dt) {
        auto pl = PlayLayer::get();
        if (pl) {
            auto mode = macroMode();
            if (mode == "AutoSolve" && g_solving) {
                if (g_solverInit) {
                    g_solverInit = false;
                    solverStart(pl);
                } else if (g_died) {
                    g_died = false;
                    tryNode(pl, true);
                } else if (g_frame >= g_segEnd) {
                    commitSegment(pl);
                }
            } else if (mode == "Play") {
                while (g_idx < g_macro.size() && g_macro[g_idx].frame <= g_frame) {
                    GJBaseGameLayer::handleButton(g_macro[g_idx].down, 1, true);
                    g_idx++;
                }
            }
        }
        GJBaseGameLayer::processCommands(dt);
        g_frame++;
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        if (PlayLayer::get() && button == 1 && isPlayer1) {
            auto mode = macroMode();
            if ((mode == "Play" || mode == "AutoSolve") && !g_inject) return;
            if (mode == "Record") g_macro.push_back({g_frame, down});
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }
};
