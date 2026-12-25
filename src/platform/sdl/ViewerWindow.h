// Separate SDL window that views the live Ni scene through the game's D3D11 renderer.
#pragma once

#include "core/Types.h"
#include "engine/ni/NiRefObject.h"
#include "game/script/ScriptDebugInfo.h"

#include <SDL3/SDL.h>

#include <cstddef>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fut::ni {
class NiAVObject;
class NiNode;
class NiSequence;
class NiTimeController;
class NiKeyframeManager;
class NiFltAnimationNode;
}
namespace fut::script { struct ScriptProgram; }
namespace fut::game {
class Player;
class LevelData;
}
namespace fut::level {
class LevelAnimation;
}
namespace fut::render::nixbox {
class NiXBoxRenderer;
}
namespace fut::render::xd3d {
class D3D11Device;
}

namespace fut::platform {

struct ViewerOverlaySceneData;

class ViewerWindow {
public:
    ViewerWindow();
    ~ViewerWindow();
    ViewerWindow(const ViewerWindow&) = delete;
    ViewerWindow& operator=(const ViewerWindow&) = delete;

    bool Create();
    bool Initialize(render::nixbox::NiXBoxRenderer& renderer, render::xd3d::D3D11Device& device,
                    std::string& error);
    void Shutdown();
    bool Open() const { return window_ && open_; }
    bool HandleEvent(const SDL_Event& event);
    void Render(const game::LevelData* level);

private:
    struct RenderResources;
    void FrameScene(ni::NiAVObject* scene);
    void LookAt(float targetX, float targetY, float targetZ);
    void UpdateCameraMovement();
    void UpdateCameraTransform();
    void UpdateCameraFrustum();
    void SetMovementKey(SDL_Scancode scancode, bool down);
    void ClearMovementKeys();
    void UpdateTitle();
    bool IsTeleportButtonHit(float x, float y) const;
    void TeleportToPlayer();
    void BuildOverlay(const game::LevelData* level);
    void QueuePick(float x, float y);
    void PickObject(const game::LevelData* level, float x, float y);
    void ClearSelection();
    void UpdateSelectedScriptReferences(const game::LevelData* level);
    void SelectScriptFunction(u32 functionIndex);
    void SelectScriptReference(std::size_t referenceIndex);
    const std::string& ScriptFunctionCode(u32 functionIndex);
    void RebuildScriptFunctionList();
    void RebuildScriptSceneLookup(ni::NiAVObject* scene);
    void BuildScriptCodeLinks();
    bool HandleScriptPanelClick(float x, float y);
    bool BeginScriptVariableSplitterDrag(float x, float y);
    bool HandleScriptPanelRightClick(float x, float y);
    void UpdateScriptRuntimeDebug();
    void FocusLastScriptTracepoint();
    bool HandleLayerClick(float x, float y);
    void FocusSelection();
    void RebuildSceneHierarchy(ni::NiAVObject* scene);
    void SetSelectedObject(ni::NiAVObject* object, bool preserveScriptFunction = false);
    void UpdateSelectedAnimations(const game::LevelData* level);
    void StartAnimationPreview(std::size_t index);
    void StopAnimationPreview();
    void UpdateAnimationPreview();
    void SelectAnimationEntry(std::size_t index);

    SDL_Window* window_ = nullptr;
    bool open_ = false;
    bool initialized_ = false;
    bool paused_ = false;
    bool wireframe_ = false;
    bool lighting_ = true;
    bool rightDragging_ = false;
    bool teleportHovered_ = false;
    bool playerAvailable_ = false;
    u32 pendingWidth_ = 0, pendingHeight_ = 0;
    render::nixbox::NiXBoxRenderer* renderer_ = nullptr;
    render::xd3d::D3D11Device* device_ = nullptr;
    std::unique_ptr<RenderResources> resources_;
    std::unique_ptr<ViewerOverlaySceneData> overlaySceneData_;
    std::vector<u8> overlayPixels_;
    u32 overlayWidth_ = 0, overlayHeight_ = 0;
    u64 overlayRevision_ = 0;
    bool overlayDirty_ = true;
    bool pendingPick_ = false;
    float pendingPickX_ = 0, pendingPickY_ = 0;
    ni::NiAVObject* lastScene_ = nullptr;
    ni::NiPointer<ni::NiAVObject> selectedObject_;  // holds the selected node alive until selection changes
    std::vector<std::string> selectionDetails_;
    struct HierarchyEntry {
        ni::NiPointer<ni::NiAVObject> object;
        std::size_t parentIndex = static_cast<std::size_t>(-1);
        std::size_t subtreeEnd = 0;
        u32 childCount = 0;
        u16 depth = 0;
        std::string displayText;
        std::string searchText;
    };
    std::vector<HierarchyEntry> hierarchyEntries_;
    std::vector<std::size_t> hierarchyVisibleIndices_;
    std::unordered_set<const ni::NiAVObject*> hierarchyExpanded_;
    std::string hierarchySearch_;
    std::size_t hierarchyScroll_ = 0;
    std::size_t hierarchyMatchCount_ = 0;
    bool hierarchyOpen_ = false;
    bool hierarchySearchFocused_ = false;
    bool hierarchyTruncated_ = false;
    bool hierarchyRowsDirty_ = true;

    struct ScriptCodeLink {
        enum class Kind : u8 { SceneObject, GotoLabel };
        std::size_t lineIndex = 0;
        std::size_t startChar = 0;
        std::size_t endChar = 0;
        ni::NiAVObject* object = nullptr;
        Kind kind = Kind::SceneObject;
        std::size_t targetLine = static_cast<std::size_t>(-1);
        // Current on-screen character range; it can differ from source offsets when a long line is elided
        // to keep its GOTO destination visible inside the code column.
        std::size_t displayStartChar = static_cast<std::size_t>(-1);
        std::size_t displayEndChar = static_cast<std::size_t>(-1);
    };
    std::string scriptSearch_;
    bool scriptSearchFocused_ = false;
    bool scriptSearchInCode_ = false;
    std::vector<u32> scriptVisibleFunctions_;
    std::size_t scriptFunctionScroll_ = 0;
    std::size_t scriptReferenceScroll_ = 0;
    std::size_t selectedScriptFunction_ = static_cast<std::size_t>(-1);
    std::size_t scriptNavigationLine_ = static_cast<std::size_t>(-1);
    std::unordered_map<u32, std::string> scriptFunctionCodeCache_;
    std::unordered_map<u32, std::vector<u32>> scriptFunctionLineOffsetCache_;
    std::vector<u32> scriptCodeLineOffsets_;
    struct ScriptVariableRow { std::string text; bool header = false; std::string value; };
    struct ScriptVariableDisplayRow { std::string text; bool header = false; bool value = false; };
    float scriptVariablePanelWidth_ = 360.0f;
    bool scriptVariableSplitterDragging_ = false;
    std::vector<ScriptVariableRow> scriptVariableRows_;
    std::vector<ScriptVariableDisplayRow> scriptVariableDisplayRows_;
    std::size_t scriptVariableScroll_ = 0;
    script::ScriptProgram* scriptProgram_ = nullptr;
    u64 scriptTracepointSequence_ = 0;
    u32 lastExecutedScriptFunction_ = ~u32(0);
    u32 lastExecutedScriptOffset_ = ~u32(0);
    std::unordered_map<std::string, ni::NiAVObject*> scriptSceneObjectLookup_;
    ni::NiAVObject* scriptSceneLookupScene_ = nullptr;
    std::vector<ScriptCodeLink> scriptCodeLinks_;

    struct AnimationEntry {
        enum class Kind : u8 { LevelClip, Controller, Flipbook } kind = Kind::Controller;
        ni::NiPointer<ni::NiAVObject> source;
        ni::NiPointer<ni::NiSequence> sequence;
        ni::NiPointer<ni::NiTimeController> controller;
        const fut::level::LevelAnimation* runtimeAnimation = nullptr; // validated against current LevelAnimations before use
        std::string label;
        std::string details;
        std::string runtimeState;
        std::string textKeySummary;
        float duration = 0.0f;
        bool previewable = false;
    };
    std::vector<AnimationEntry> animationEntries_;
    std::size_t selectedAnimationEntry_ = 0;
    std::size_t animationScroll_ = 0;
    bool animationPanelOpen_ = false;
    bool animationEntriesDirty_ = true;
    bool animationPreviewActive_ = false;
    bool animationPreviewPlaying_ = false;
    bool animationPreviewLoop_ = true;
    float animationPreviewTime_ = 0.0f;
    float animationPreviewDuration_ = 0.0f;
    float animationPreviewSpeed_ = 1.0f;
    Uint64 animationPreviewLastUpdateNs_ = 0;
    std::string animationPreviewStatus_;
    ni::NiPointer<ni::NiNode> animationPreviewScene_;
    ni::NiPointer<ni::NiAVObject> animationPreviewObject_;
    ni::NiPointer<ni::NiKeyframeManager> animationPreviewManager_;
    ni::NiPointer<ni::NiSequence> animationPreviewSequence_;
    ni::NiPointer<ni::NiFltAnimationNode> animationPreviewFlipbook_;
    float savedPreviewCameraPosition_[3] = {};
    float savedPreviewYaw_ = 0.0f;
    float savedPreviewPitch_ = 0.0f;
    float savedPreviewSceneScale_ = 1000.0f;
    float savedPreviewMoveSpeed_ = 50.0f;
    bool savedPreviewPaused_ = false;
    bool hierarchyRefreshPending_ = false;
    bool selectionNeedsScriptUpdate_ = false;
    bool preserveScriptFunctionOnObjectSelection_ = false;
    std::shared_ptr<script::ScriptDebugInfo> selectedScriptDebugInfo_;
    std::vector<script::ScriptReferenceInfo> scriptReferences_;
    std::vector<std::string> scriptCodeLines_;
    std::size_t scriptCodeScroll_ = 0;
    bool scriptPanelOpen_ = false;
    Uint64 selectionDetailsUpdatedNs_ = 0;
    bool showObjectPicking_ = true;
    bool showTriggers_ = true;
    bool showSpheres_ = true;
    bool showEntities_ = true;
    bool showLinks_ = true;
    bool showOtherMarkers_ = false;
    bool showRooms_ = false;
    bool showWalls_ = false;
    bool showPortals_ = false;
    bool showLedges_ = false;
    float playerPosition_[3] = {};
    float playerForward_[3] = {1.0f, 0.0f, 0.0f};
    float playerCameraDistance_ = 15.0f;
    float playerCameraHeight_ = 6.5f;
    float playerLookAtHeight_ = 3.5f;
    struct MovementKeys {
        bool forward = false;
        bool backward = false;
        bool left = false;
        bool right = false;
        bool up = false;
        bool down = false;
        bool boost = false;
    } movement_;
    float yaw_ = 0.0f;
    float pitch_ = -0.42f;
    float moveSpeed_ = 50.0f;
    float boostMultiplier_ = 4.0f;
    float sceneScale_ = 1000.0f;
    float verticalFovDegrees_ = 90.0f;
    float nearClip_ = 1.0f;
    float farClip_ = 10000.0f;
    float cameraPosition_[3] = {0.0f, 200.0f, 400.0f};
    Uint64 lastCameraUpdateNs_ = 0;
    Uint64 lastSelectionValidationNs_ = 0;
};

}  // namespace fut::platform
