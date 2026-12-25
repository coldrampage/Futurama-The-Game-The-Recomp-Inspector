// Optional second SDL window for inspecting a read-only snapshot of the active game state.
#pragma once

#include "game/debug/InspectorSnapshot.h"

#include <SDL3/SDL.h>

#include <cstddef>
#include <string>
#include <vector>

namespace fut::platform {

class InspectorWindow {
public:
    InspectorWindow() = default;
    ~InspectorWindow();
    InspectorWindow(const InspectorWindow&) = delete;
    InspectorWindow& operator=(const InspectorWindow&) = delete;

    bool Create();
    bool Open() const { return window_ && open_; }
    bool HandleEvent(const SDL_Event& event);
    void Render(const game::debug::InspectorSnapshot& snapshot);
    game::debug::SnapshotOptions SnapshotRequirements() const;
    u32 SnapshotIntervalMs() const;
    u64 CollectionRevision() const { return collectionRevision_; }
    int PageIndex() const { return static_cast<int>(page_); }

private:
    enum class Page { Overview, Objects, Scene, Scripts, Console };

    void SetPage(Page page);
    void ToggleCollection(Page page);
    bool CollectionEnabled(Page page) const;
    SDL_FRect CollectionControlRect(int index, float width) const;
    void DrawText(float x, float y, const std::string& text, bool selected = false, int depth = 0);
    void DrawRows(const std::vector<std::string>& rows, float top, float lineHeight, float width);
    void RenderOverview(const game::debug::InspectorSnapshot& snapshot, float width, float height);
    void RenderObjects(const game::debug::InspectorSnapshot& snapshot, float width, float height);
    void RenderScene(const game::debug::InspectorSnapshot& snapshot, float width, float height);
    void RenderScripts(const game::debug::InspectorSnapshot& snapshot, float width, float height);
    void RenderConsole(const game::debug::InspectorSnapshot& snapshot, float width, float height);

    SDL_Window* window_ = nullptr;
    SDL_Renderer* renderer_ = nullptr;
    bool open_ = false;
    // Start in the event-driven console. Expensive game-state collectors are opt-in.
    Page page_ = Page::Console;
    bool collectOverview_ = false;
    bool collectObjects_ = false;
    bool collectScene_ = false;
    bool collectThreads_ = false;
    u64 collectionRevision_ = 0;
    std::size_t selected_ = 0;
    std::size_t scroll_ = 0;
    int objectRowsFrame_ = -2;
    int sceneRowsFrame_ = -2;
    int threadRowsFrame_ = -2;
    u64 consoleRowsRevision_ = ~u64(0);
    std::vector<std::string> objectRows_;
    std::vector<std::string> sceneRows_;
    std::vector<std::string> threadRows_;
    std::vector<std::string> consoleRows_;
};

}  // namespace fut::platform
