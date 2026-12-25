#include "platform/sdl/InspectorWindow.h"

#include <algorithm>
#include <iomanip>
#include <sstream>

namespace fut::platform {
namespace {
constexpr float kMargin = 16.0f;
constexpr float kLineHeight = 17.0f;
constexpr std::size_t kMaxRows = 4096;

std::string Position(float x, float y, float z) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(2) << x << ", " << y << ", " << z;
    return out.str();
}

std::string ShortName(const std::string& a, const std::string& b) {
    return !a.empty() ? a : (!b.empty() ? b : "(unnamed)");
}

}  // namespace

InspectorWindow::~InspectorWindow() {
    if (renderer_) SDL_DestroyRenderer(renderer_);
    if (window_) SDL_DestroyWindow(window_);
}

bool InspectorWindow::Create() {
    if (window_) return true;
    window_ = SDL_CreateWindow("Futurama — Live Inspector", 1040, 760,
                               SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN);
    if (!window_) {
        SDL_Log("Inspector: SDL_CreateWindow failed: %s", SDL_GetError());
        return false;
    }
    renderer_ = SDL_CreateRenderer(window_, "software");
    if (!renderer_) {
        SDL_Log("Inspector: SDL_CreateRenderer failed: %s", SDL_GetError());
        SDL_DestroyWindow(window_);
        window_ = nullptr;
        return false;
    }
    open_ = true;
    SDL_ShowWindow(window_);
    return true;
}

void InspectorWindow::SetPage(Page page) {
    if (page_ == page) return;
    page_ = page;
    selected_ = 0;
    scroll_ = 0;
}

void InspectorWindow::ToggleCollection(Page page) {
    bool* enabled = nullptr;
    switch (page) {
    case Page::Overview: enabled = &collectOverview_; break;
    case Page::Objects: enabled = &collectObjects_; break;
    case Page::Scene: enabled = &collectScene_; break;
    case Page::Scripts: enabled = &collectThreads_; break;
    case Page::Console: return; // Console is an event stream, not a polled game-state collector.
    }
    if (enabled) {
        *enabled = !*enabled;
        ++collectionRevision_;
    }
}

bool InspectorWindow::CollectionEnabled(Page page) const {
    switch (page) {
    case Page::Overview: return collectOverview_;
    case Page::Objects: return collectObjects_;
    case Page::Scene: return collectScene_;
    case Page::Scripts: return collectThreads_;
    case Page::Console: return true;
    }
    return false;
}

SDL_FRect InspectorWindow::CollectionControlRect(int index, float width) const {
    // Relative layout keeps the controls aligned when the inspector is resized.
    const float buttonWidth = width * 0.155f;
    const float x = width * (0.085f + float(index) * 0.165f);
    return SDL_FRect{x, 56.0f, buttonWidth, 26.0f};
}

game::debug::SnapshotOptions InspectorWindow::SnapshotRequirements() const {
    game::debug::SnapshotOptions options;
    options.includeOverview = page_ == Page::Overview && collectOverview_;
    options.includeObjects = page_ == Page::Objects && collectObjects_;
    options.includeScene = page_ == Page::Scene && collectScene_;
    options.includeThreads = page_ == Page::Scripts && collectThreads_;
    return options;
}

u32 InspectorWindow::SnapshotIntervalMs() const {
    switch (page_) {
    case Page::Overview: return 100;  // summary/counts: 10 Hz
    case Page::Objects: return 200;   // world positions and object details: 5 Hz
    case Page::Scene: return 500;     // full scene traversal: 2 Hz
    case Page::Scripts: return 100;   // live VM thread state: 10 Hz
    case Page::Console: return 1000;  // console messages arrive independently every game frame
    }
    return 200;
}

bool InspectorWindow::HandleEvent(const SDL_Event& event) {
    if (!window_) return false;
    const Uint32 id = SDL_GetWindowID(window_);
    Uint32 eventId = 0;
    switch (event.type) {
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
    case SDL_EVENT_WINDOW_FOCUS_LOST:
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
        eventId = event.window.windowID;
        break;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        eventId = event.key.windowID;
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        eventId = event.button.windowID;
        break;
    case SDL_EVENT_MOUSE_MOTION:
        eventId = event.motion.windowID;
        break;
    default:
        break;
    }
    if (eventId != id) return false;

    if (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
        open_ = false;
        SDL_HideWindow(window_);
        return true;
    }
    if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
        if (event.button.button == SDL_BUTTON_LEFT) {
            int pixelWidth = 0, pixelHeight = 0;
            int logicalWidth = 0, logicalHeight = 0;
            SDL_GetWindowSizeInPixels(window_, &pixelWidth, &pixelHeight);
            SDL_GetWindowSize(window_, &logicalWidth, &logicalHeight);
            const float scaleX = logicalWidth > 0 ? float(pixelWidth) / float(logicalWidth) : 1.0f;
            const float scaleY = logicalHeight > 0 ? float(pixelHeight) / float(logicalHeight) : 1.0f;
            const float x = event.button.x * scaleX;
            const float y = event.button.y * scaleY;
            for (int i = 0; i < 4; ++i) {
                const SDL_FRect rect = CollectionControlRect(i, float(pixelWidth));
                if (x >= rect.x && x < rect.x + rect.w && y >= rect.y && y < rect.y + rect.h) {
                    ToggleCollection(static_cast<Page>(i));
                    break;
                }
            }
        }
        return true;
    }
    if (event.type != SDL_EVENT_KEY_DOWN || event.key.repeat) return true;

    switch (event.key.key) {
    case SDLK_1: ToggleCollection(Page::Overview); break;
    case SDLK_2: ToggleCollection(Page::Objects); break;
    case SDLK_3: ToggleCollection(Page::Scene); break;
    case SDLK_4: ToggleCollection(Page::Scripts); break;
    case SDLK_TAB:
        SetPage(static_cast<Page>((static_cast<int>(page_) + 1) % 5));
        break;
    case SDLK_F1: SetPage(Page::Overview); break;
    case SDLK_F2: SetPage(Page::Objects); break;
    case SDLK_F3: SetPage(Page::Scene); break;
    case SDLK_F4: SetPage(Page::Scripts); break;
    case SDLK_F5: SetPage(Page::Console); break;
    case SDLK_UP:
        if (selected_ > 0) --selected_;
        break;
    case SDLK_DOWN:
        if (selected_ + 1 < kMaxRows) ++selected_;
        break;
    case SDLK_PAGEUP:
        scroll_ = scroll_ > 20 ? scroll_ - 20 : 0;
        selected_ = scroll_;
        break;
    case SDLK_PAGEDOWN:
        scroll_ += 20;
        selected_ = scroll_;
        break;
    case SDLK_HOME:
        selected_ = scroll_ = 0;
        break;
    case SDLK_END:
        selected_ = kMaxRows - 1;
        break;
    default:
        break;
    }
    return true;
}

void InspectorWindow::DrawText(float x, float y, const std::string& text, bool selected, int depth) {
    if (selected) {
        SDL_FRect highlight{x, y - 1.0f, 1000.0f - x, kLineHeight};
        SDL_SetRenderDrawColor(renderer_, 40, 65, 92, 255);
        SDL_RenderFillRect(renderer_, &highlight);
    }
    SDL_SetRenderDrawColor(renderer_, selected ? 245 : 205, selected ? 245 : 215, selected ? 255 : 225, 255);
    SDL_RenderDebugText(renderer_, x + float(std::max(depth, 0)) * 14.0f, y, text.c_str());
}

void InspectorWindow::DrawRows(const std::vector<std::string>& rows, float top, float lineHeight, float width) {
    int h = 0;
    SDL_GetWindowSizeInPixels(window_, nullptr, &h);
    const std::size_t visible = top < float(h) ? static_cast<std::size_t>((float(h) - top - 10.0f) / lineHeight) : 0;
    if (rows.empty()) {
        DrawText(kMargin, top, "(no entries)");
        return;
    }
    if (selected_ >= rows.size()) selected_ = rows.size() - 1;
    if (selected_ < scroll_) scroll_ = selected_;
    if (visible && selected_ >= scroll_ + visible) scroll_ = selected_ - visible + 1;
    const std::size_t end = std::min(rows.size(), scroll_ + visible);
    float y = top;
    for (std::size_t i = scroll_; i < end; ++i, y += lineHeight) {
        DrawText(kMargin, y, rows[i], i == selected_);
    }
    (void)width;
}

void InspectorWindow::RenderOverview(const game::debug::InspectorSnapshot& s, float, float) {
    if (!collectOverview_) {
        DrawText(kMargin, 100.0f, "Overview collection is paused. Enable Overview in the collection bar above (or press 1). All object/stage counting is skipped.");
        return;
    }
    float y = 100.0f;
    auto line = [&](const std::string& text) { DrawText(kMargin, y, text); y += 24.0f; };
    line("Context: " + s.context + "    frame: " + std::to_string(s.frame));
    if (!s.hasLevel) {
        line("No active level (the game may be in the intro, front end, or a transition).");
        line("Live level data will appear here when Ingame has loaded a level.");
        line("Script console: " + std::string(s.scriptLogging ? "enabled" : "disabled"));
        return;
    }
    line("Level: " + s.levelName);
    line("Current stage: " + s.currentStage);
    line("Player type: " + std::to_string(s.playerType) + "    health: " + Position(s.playerHealth, s.playerMaxHealth, 0));
    line("Player world position: " + Position(s.playerX, s.playerY, s.playerZ));
    line("Objects: " + std::to_string(s.objectCount) + "    scene graph: deferred (open F3 to inspect)");
    line("Script threads: " + std::to_string(s.scriptThreadCount) + "    VM memory: " + std::to_string(s.scriptMemoryBytes));
    line("Stages:");
    for (const auto& stage : s.stages) {
        std::string state = stage.loaded ? "loaded" : (stage.streamPending ? "streaming" : "not loaded");
        line(std::string(stage.current ? " > " : "   ") + stage.name + "  [" + state + "]  objects=" +
             std::to_string(stage.objectCount) + "  rooms=" + std::to_string(stage.roomCount) +
             "  instances=" + std::to_string(stage.instanceCount));
    }
    line("Script log: " + std::string(s.scriptLogging ? "enabled" : "disabled") +
         "    captured lines: " + std::to_string(s.consoleLines.size()));
    if (!s.consoleLines.empty()) {
        line("Latest script output:");
        const std::size_t start = s.consoleLines.size() > 5 ? s.consoleLines.size() - 5 : 0;
        for (std::size_t i = start; i < s.consoleLines.size(); ++i) line(s.consoleLines[i]);
    }
}

void InspectorWindow::RenderObjects(const game::debug::InspectorSnapshot& s, float, float) {
    if (!collectObjects_) {
        DrawText(kMargin, 100.0f, "Object collection is PAUSED. Enable Objects in the collection bar above (or press 2).");
        return;
    }
    if (objectRowsFrame_ != s.frame) {
        objectRows_.clear();
        objectRows_.reserve(s.objects.size());
        for (const auto& o : s.objects) {
            std::ostringstream line;
            line << (o.player ? "[PLAYER] " : "         ") << "id=" << std::setw(4) << o.id << "  "
                 << std::left << std::setw(22) << ShortName(o.definitionName, o.nodeName) << std::right
                 << "  " << std::setw(16) << o.definitionClass << "  xyz=" << Position(o.x, o.y, o.z)
                 << "  flags=0x" << std::hex << o.stateFlags;
            if (o.character) line << std::dec << "  HP=" << o.health << '/' << o.maxHealth << " type=" << o.characterType;
            objectRows_.push_back(line.str());
        }
        objectRowsFrame_ = s.frame;
    }
    DrawText(kMargin, 100.0f, "Object list: " + std::to_string(s.objects.size()) + " captured (Up/Down to select)");
    DrawRows(objectRows_, 126.0f, kLineHeight, 0);
}

void InspectorWindow::RenderScene(const game::debug::InspectorSnapshot& s, float, float) {
    if (!collectScene_) {
        DrawText(kMargin, 100.0f, "Scene collection is PAUSED. Enable Scene in the collection bar above (or press 3). Recursive Ni traversal is skipped.");
        return;
    }
    if (sceneRowsFrame_ != s.frame) {
        sceneRows_.clear();
        sceneRows_.reserve(s.sceneNodes.size());
        for (const auto& n : s.sceneNodes) {
            std::ostringstream line;
            line << n.className << "  " << ShortName(n.name, "") << "  xyz=" << Position(n.x, n.y, n.z)
                 << "  scale=" << std::fixed << std::setprecision(2) << n.scale
                 << "  flags=0x" << std::hex << n.flags << "  children=" << std::dec << n.childCount;
            sceneRows_.push_back(std::string(static_cast<std::size_t>(std::max(0, n.depth)) * 2, ' ') + line.str());
        }
        sceneRowsFrame_ = s.frame;
    }
    DrawText(kMargin, 100.0f, "Live Ni scene graph: " + std::to_string(s.sceneNodes.size()) + " nodes captured");
    DrawRows(sceneRows_, 126.0f, kLineHeight, 0);
}

void InspectorWindow::RenderScripts(const game::debug::InspectorSnapshot& s, float, float) {
    if (!collectThreads_) {
        DrawText(kMargin, 100.0f, "Script-thread collection is PAUSED. Enable Scripts in the collection bar above (or press 4). FsDebugPrint capture remains active in Console.");
        return;
    }
    if (threadRowsFrame_ != s.frame) {
        threadRows_.clear();
        threadRows_.reserve(s.threads.size());
        for (const auto& t : s.threads) {
            std::ostringstream line;
            line << "tag=" << std::setw(8) << t.tag << "  pc=0x" << std::hex << t.pcOffset << std::dec
                 << "  timer=" << std::fixed << std::setprecision(3) << t.timer
                 << "  wait=" << t.wait << "  ended=" << (t.ended ? "yes" : "no")
                 << "  finished=" << (t.finished ? "yes" : "no");
            threadRows_.push_back(line.str());
        }
        threadRowsFrame_ = s.frame;
    }
    DrawText(kMargin, 100.0f, "VM threads: " + std::to_string(s.scriptThreadCount) +
             " global / " + std::to_string(s.threads.size()) + " in the active level program");
    DrawRows(threadRows_, 126.0f, kLineHeight, 0);
}

void InspectorWindow::RenderConsole(const game::debug::InspectorSnapshot& s, float, float) {
    if (consoleRowsRevision_ != s.consoleRevision) {
        consoleRows_ = s.consoleLines;
        consoleRowsRevision_ = s.consoleRevision;
    }
    DrawText(kMargin, 100.0f, std::string("FsDebugPrint capture: ") + (s.scriptLogging ? "ON" : "OFF") +
             "    " + std::to_string(consoleRows_.size()) + " recent lines (newest at bottom)");
    DrawRows(consoleRows_, 126.0f, kLineHeight, 0);
}

void InspectorWindow::Render(const game::debug::InspectorSnapshot& snapshot) {
    if (!Open() || !renderer_) return;
    int width = 0, height = 0;
    SDL_GetWindowSizeInPixels(window_, &width, &height);
    SDL_SetRenderDrawColor(renderer_, 18, 21, 26, 255);
    SDL_RenderClear(renderer_);

    SDL_SetRenderDrawColor(renderer_, 64, 72, 84, 255);
    SDL_FRect header{0, 0, static_cast<float>(width), 88.0f};
    SDL_RenderFillRect(renderer_, &header);
    SDL_SetRenderDrawColor(renderer_, 238, 242, 248, 255);
    SDL_RenderDebugText(renderer_, kMargin, 12.0f, "FUTURAMA RECOMP  /  LIVE INSPECTOR");
    const char* pages[] = {"F1 Overview", "F2 Objects", "F3 Scene", "F4 Scripts", "F5 Console"};
    const int active = static_cast<int>(page_);
    float x = kMargin;
    for (int i = 0; i < 5; ++i) {
        SDL_SetRenderDrawColor(renderer_, i == active ? 255 : 185, i == active ? 220 : 195,
                               i == active ? 130 : 210, 255);
        SDL_RenderDebugText(renderer_, x, 37.0f, pages[i]);
        x += 116.0f;
    }
    SDL_SetRenderDrawColor(renderer_, 165, 178, 194, 255);
    SDL_RenderDebugText(renderer_, std::max(16.0f, static_cast<float>(width) - 330.0f), 37.0f,
                        "TAB: next page   Up/Down: select");

    SDL_SetRenderDrawColor(renderer_, 165, 178, 194, 255);
    SDL_RenderDebugText(renderer_, kMargin, 65.0f, "COLLECT");
    const char* collectionNames[] = {"1 Overview", "2 Objects", "3 Scene", "4 Scripts"};
    for (int i = 0; i < 4; ++i) {
        const SDL_FRect rect = CollectionControlRect(i, static_cast<float>(width));
        const bool enabled = CollectionEnabled(static_cast<Page>(i));
        SDL_SetRenderDrawColor(renderer_, enabled ? 40 : 48, enabled ? 82 : 54, enabled ? 62 : 62, 255);
        SDL_RenderFillRect(renderer_, &rect);
        SDL_SetRenderDrawColor(renderer_, enabled ? 105 : 95, enabled ? 175 : 110, enabled ? 125 : 125, 255);
        SDL_RenderRect(renderer_, &rect);
        SDL_SetRenderDrawColor(renderer_, enabled ? 220 : 165, enabled ? 245 : 180, enabled ? 225 : 195, 255);
        const std::string label = std::string(collectionNames[i]) + (enabled ? " [ON]" : " [OFF]");
        SDL_RenderDebugText(renderer_, rect.x + 7.0f, rect.y + 8.0f, label.c_str());
    }
    SDL_SetRenderDrawColor(renderer_, 165, 205, 185, 255);
    SDL_RenderDebugText(renderer_, width * 0.765f, 65.0f, "Console: EVENT-DRIVEN");

    switch (page_) {
    case Page::Overview: RenderOverview(snapshot, float(width), float(height)); break;
    case Page::Objects: RenderObjects(snapshot, float(width), float(height)); break;
    case Page::Scene: RenderScene(snapshot, float(width), float(height)); break;
    case Page::Scripts: RenderScripts(snapshot, float(width), float(height)); break;
    case Page::Console: RenderConsole(snapshot, float(width), float(height)); break;
    }
    SDL_RenderPresent(renderer_);
}

}  // namespace fut::platform
