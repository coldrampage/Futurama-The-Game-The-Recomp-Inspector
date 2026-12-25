// A live second camera using the same NiXBoxRenderer and D3D11 device as the game.
// The auxiliary pass has its own NiCamera and render texture; it never borrows the HUD head camera or game camera.
#include "platform/sdl/ViewerWindow.h"

#include "engine/ni/NiCull.h"
#include "engine/ni/NiObjects.h"
#include "engine/ni/NiClone.h"
#include "engine/ni/NiKeyframeManager.h"
#include "game/defs/CharacterDef.h"
#include "game/object/Character.h"
#include "platform/sdl/Window.h"
#include "game/level/LevelData.h"
#include "game/level/LevelAnimation.h"
#include "game/script/ScriptVM.h"
#include "render/nixbox/NiXBoxRenderer.h"
#include "render/nixbox/NiXBoxGeometryBuffers.h"
#include "render/xd3d/D3D11Device.h"

#include <algorithm>
#include <cctype>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <sstream>

namespace fut::platform {
namespace {

struct Vec3 {
    float x = 0, y = 0, z = 0;
};

Vec3 Add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 Sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 Scale(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float Dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 Cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
Vec3 Normalize(Vec3 v) {
    const float length = std::sqrt(std::max(Dot(v, v), 1.0e-12f));
    return Scale(v, 1.0f / length);
}

Vec3 CameraForward(float yaw, float pitch) {
    const float cp = std::cos(pitch);
    return {-std::sin(yaw) * cp, std::sin(pitch), -std::cos(yaw) * cp};
}

constexpr float kTeleportButtonX = 12.0f;
constexpr float kTeleportButtonY = 12.0f;
constexpr float kTeleportButtonWidth = 248.0f;
constexpr float kTeleportButtonHeight = 48.0f;

HWND__* NativeHandle(SDL_Window* window) {
#ifdef _WIN32
    if (!window) return nullptr;
    return static_cast<HWND__*>(SDL_GetPointerProperty(SDL_GetWindowProperties(window),
                                                       SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
#else
    return reinterpret_cast<HWND__*>(window);         // DXVK-native: SDL_Window* is the WSI handle
#endif
}


struct OverlayCanvas {
    u32 width = 0, height = 0;
    std::vector<u8> pixels;

    OverlayCanvas(u32 w, u32 h) : width(w), height(h), pixels(size_t(w) * h * 4, 0) {}

    void Pixel(int x, int y, u32 rgba) {
        if (x < 0 || y < 0 || x >= int(width) || y >= int(height)) return;
        const u8 sr = u8(rgba >> 24), sg = u8(rgba >> 16), sb = u8(rgba >> 8), sa = u8(rgba);
        if (!sa) return;
        u8* d = pixels.data() + (size_t(y) * width + u32(x)) * 4;
        const u32 inv = 255 - sa;
        const u32 dstAlpha = d[3];
        const u32 outAlpha = sa + (dstAlpha * inv + 127) / 255;
        if (!outAlpha) return;
        const u32 dstWeight = (dstAlpha * inv + 127) / 255;
        d[0] = u8((u32(sr) * sa + u32(d[0]) * dstWeight + outAlpha / 2) / outAlpha);
        d[1] = u8((u32(sg) * sa + u32(d[1]) * dstWeight + outAlpha / 2) / outAlpha);
        d[2] = u8((u32(sb) * sa + u32(d[2]) * dstWeight + outAlpha / 2) / outAlpha);
        d[3] = u8(outAlpha);
    }

    void FillRect(int x, int y, int w, int h, u32 color) {
        for (int py = std::max(y, 0); py < std::min(y + h, int(height)); ++py)
            for (int px = std::max(x, 0); px < std::min(x + w, int(width)); ++px) Pixel(px, py, color);
    }

    void Rect(int x, int y, int w, int h, u32 color) {
        Line(x, y, x + w - 1, y, color);
        Line(x, y + h - 1, x + w - 1, y + h - 1, color);
        Line(x, y, x, y + h - 1, color);
        Line(x + w - 1, y, x + w - 1, y + h - 1, color);
    }

    void Line(int x0, int y0, int x1, int y1, u32 color) {
        // Clip before Bresenham: room edges can project far outside the viewport, and walking every off-screen
        // pixel would turn a single debug line into a large CPU loop.
        const double dx0 = double(x1) - x0, dy0 = double(y1) - y0;
        double t0 = 0.0, t1 = 1.0;
        auto clip = [&](double p, double q) {
            if (std::abs(p) < 1.0e-12) return q >= 0.0;
            const double r = q / p;
            if (p < 0.0) { if (r > t1) return false; t0 = std::max(t0, r); }
            else { if (r < t0) return false; t1 = std::min(t1, r); }
            return true;
        };
        if (!clip(-dx0, double(x0)) || !clip(dx0, double(int(width) - 1 - x0)) ||
            !clip(-dy0, double(y0)) || !clip(dy0, double(int(height) - 1 - y0)) || t0 > t1) return;
        const int clippedX0 = int(std::lround(double(x0) + t0 * dx0));
        const int clippedY0 = int(std::lround(double(y0) + t0 * dy0));
        const int clippedX1 = int(std::lround(double(x0) + t1 * dx0));
        const int clippedY1 = int(std::lround(double(y0) + t1 * dy0));
        x0 = clippedX0, y0 = clippedY0, x1 = clippedX1, y1 = clippedY1;
        const int dx = std::abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
        const int dy = -std::abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
        int err = dx + dy;
        for (;;) {
            Pixel(x0, y0, color);
            if (x0 == x1 && y0 == y1) break;
            const int e2 = 2 * err;
            if (e2 >= dy) err += dy, x0 += sx;
            if (e2 <= dx) err += dx, y0 += sy;
        }
    }

    static std::array<u8, 7> Glyph(char c) {
        switch (c) {
        case 'A': return {14,17,17,31,17,17,17}; case 'B': return {30,17,17,30,17,17,30};
        case 'C': return {14,17,16,16,16,17,14}; case 'D': return {30,17,17,17,17,17,30};
        case 'E': return {31,16,16,30,16,16,31}; case 'F': return {31,16,16,30,16,16,16};
        case 'G': return {14,17,16,23,17,17,15}; case 'H': return {17,17,17,31,17,17,17};
        case 'I': return {14,4,4,4,4,4,14}; case 'J': return {7,2,2,2,18,18,12};
        case 'K': return {17,18,20,24,20,18,17}; case 'L': return {16,16,16,16,16,16,31};
        case 'M': return {17,27,21,21,17,17,17}; case 'N': return {17,25,21,19,17,17,17};
        case 'O': return {14,17,17,17,17,17,14}; case 'P': return {30,17,17,30,16,16,16};
        case 'Q': return {14,17,17,17,21,18,13}; case 'R': return {30,17,17,30,20,18,17};
        case 'S': return {15,16,16,14,1,1,30}; case 'T': return {31,4,4,4,4,4,4};
        case 'U': return {17,17,17,17,17,17,14}; case 'V': return {17,17,17,17,17,10,4};
        case 'W': return {17,17,17,21,21,21,10}; case 'X': return {17,17,10,4,10,17,17};
        case 'Y': return {17,17,10,4,4,4,4}; case 'Z': return {31,1,2,4,8,16,31};
        case '0': return {14,17,19,21,25,17,14}; case '1': return {4,12,4,4,4,4,14};
        case '2': return {14,17,1,2,4,8,31}; case '3': return {30,1,1,14,1,1,30};
        case '4': return {2,6,10,18,31,2,2}; case '5': return {31,16,16,30,1,1,30};
        case '6': return {14,16,16,30,17,17,14}; case '7': return {31,1,2,4,8,8,8};
        case '8': return {14,17,17,14,17,17,14}; case '9': return {14,17,17,15,1,1,14};
        case ':': return {0,4,4,0,4,4,0}; case '.': return {0,0,0,0,0,4,4};
        case ',': return {0,0,0,0,4,4,8}; case '-': return {0,0,0,31,0,0,0};
        case '+': return {0,4,4,31,4,4,0}; case '/': return {1,2,2,4,8,8,16};
        case '[': return {14,8,8,8,8,8,14}; case ']': return {14,2,2,2,2,2,14};
        case '(': return {2,4,8,8,8,4,2}; case ')': return {8,4,2,2,2,4,8};
        case '{': return {3,4,4,24,4,4,3}; case '}': return {24,4,4,3,4,4,24};
        case '<': return {1,2,4,8,4,2,1}; case '>': return {16,8,4,2,4,8,16};
        case '_': return {0,0,0,0,0,0,31}; case '|': return {4,4,4,4,4,4,4};
        case '#': return {10,31,10,10,31,10,0}; case '*': return {0,21,14,31,14,21,0};
        case '=': return {0,31,0,31,0,0,0}; case ';': return {0,4,4,0,4,4,8};
        case '!': return {4,4,4,4,4,0,4}; case '"': return {10,10,0,0,0,0,0};
        case '\'': return {4,4,0,0,0,0,0}; case '%': return {24,25,2,4,8,19,3};
        case '$': return {4,15,20,14,5,30,4}; case '&': return {12,18,20,8,21,18,13};
        case '@': return {14,17,23,21,23,16,14}; case '~': return {0,0,9,22,0,0,0};
        case '?': return {14,17,1,2,4,0,4}; case ' ': return {};
        default: return {31,17,1,2,4,0,4};
        }
    }

    void Text(int x, int y, std::string_view text, u32 color, int scale = 1, int maxChars = 0) {
        int count = 0;
        for (char raw : text) {
            if (maxChars > 0 && count >= maxChars) break;
            const char c = raw >= 'a' && raw <= 'z' ? char(raw - 32) : raw;
            const auto rows = Glyph(c);
            for (int ry = 0; ry < 7; ++ry)
                for (int rx = 0; rx < 5; ++rx)
                    if (rows[ry] & (1u << (4 - rx)))
                        FillRect(x + (count * 6 + rx) * scale, y + ry * scale, scale, scale, color);
            ++count;
        }
    }
};

constexpr u32 kOverlayText = 0xE8EDF5FFu;
constexpr u32 kOverlayMuted = 0x9AA8BAFFu;
constexpr u32 kOverlayPanel = 0x101820D8u;
constexpr u32 kOverlayPanelHeader = 0x263647E8u;
constexpr u32 kOverlayBorder = 0x61788DFFu;
constexpr u32 kOverlaySelected = 0xF6D85CFFu;
constexpr u32 kTriggerColor = 0xFFD400FFu;
constexpr u32 kSphereColor = 0x4DA3FFFFu;
constexpr u32 kEntityColor = 0xFF7A00FFu;
constexpr u32 kLinkColor = 0xFF3BD4FFu;
constexpr u32 kOtherColor = 0xA0A6ADFFu;
constexpr u32 kRoomColor = 0xFFD400FFu;
constexpr u32 kWallColor = 0xFF8A00FFu;
constexpr u32 kPortalColor = 0xFF3BD4FFu;
constexpr u32 kLedgeColor = 0x00E5FFFFu;

// Keep marker classification shared between drawing and picking. A marker hidden in View Layers must
// not remain selectable through its NiUDSNode's fallback sphere. Names beginning with "Ne" are
// intentionally omitted from the browser-style marker layer and are omitted from marker picking too.
int ClassifyViewerMarker(std::string_view name) {
    if (name.empty() || name.rfind("Ne", 0) == 0) return -1;
    if (name.rfind("Box::", 0) == 0) return 0;
    if (name.rfind("Sphere::", 0) == 0) return 1;
    if (name.find('|') != std::string_view::npos) return 2;
    if (name.rfind("Link", 0) == 0) return 3;
    return 4;
}

constexpr float kScriptPanelHeaderHeight = 24.0f;
constexpr float kScriptPanelTopPadding = 8.0f;
constexpr float kScriptPanelBottomPadding = 22.0f;
constexpr float kScriptCodeBottomPadding = 4.0f;
constexpr float kScriptCodeLinePitch = 18.0f;
constexpr float kScriptSearchHeight = 20.0f;
constexpr float kScriptSearchToColumnsGap = 5.0f;
constexpr float kScriptColumnHeaderHeight = 18.0f;
constexpr float kScriptFunctionRowPitch = 18.0f;
constexpr float kInspectorScriptReferenceRowsTop = 98.0f;
constexpr float kInspectorScriptReferenceRowPitch = 18.0f;
constexpr std::size_t kInspectorScriptReferenceVisibleRows = 5;
constexpr float kInspectorAnimationButtonHeight = 26.0f;
constexpr float kInspectorAnimationButtonBottomInset = 38.0f;

float ScriptPanelLogicalHeight(int logicalHeight) {
    return std::min(236.0f, std::max(160.0f, float(logicalHeight) - 292.0f));
}

float ScriptVariableInspectorWidth(float panelWidth, float functionListWidth, float requestedWidth) {
    constexpr float kMinimumWidth = 160.0f;
    constexpr float kMinimumCodeWidth = 150.0f;
    const float availableMaximum = panelWidth - functionListWidth - 12.0f - kMinimumCodeWidth - 22.0f;
    const float maximumWidth = std::max(kMinimumWidth,
        std::min(panelWidth * 0.72f, availableMaximum));
    return std::clamp(requestedWidth, kMinimumWidth, maximumWidth);
}

std::size_t ScriptCodeVisibleRows(SDL_Window* window) {
    if (!window) return 1;
    int width = 0, height = 0;
    SDL_GetWindowSize(window, &width, &height);
    if (width <= 0 || height <= 0) return 1;
    const float panelHeight = ScriptPanelLogicalHeight(height);
    const float available = panelHeight - kScriptPanelHeaderHeight - kScriptPanelTopPadding -
                            kScriptSearchHeight - kScriptSearchToColumnsGap - kScriptColumnHeaderHeight -
                            kScriptPanelBottomPadding - kScriptCodeBottomPadding;
    return std::size_t(std::max(1, int(available / kScriptCodeLinePitch)));
}

std::size_t ScriptFunctionVisibleRows(int logicalHeight) {
    const float panelHeight = ScriptPanelLogicalHeight(logicalHeight);
    const float available = panelHeight - kScriptPanelHeaderHeight - kScriptPanelTopPadding -
                            kScriptSearchHeight - kScriptSearchToColumnsGap - kScriptColumnHeaderHeight -
                            kScriptPanelBottomPadding;
    return std::size_t(std::max(1, int(available / kScriptFunctionRowPitch)));
}

constexpr float kHierarchyPanelTop = 12.0f;
constexpr float kHierarchyPanelWidth = 420.0f;
constexpr float kHierarchyHeaderHeight = 24.0f;
constexpr float kHierarchySearchTop = 32.0f;
constexpr float kHierarchySearchHeight = 28.0f;
constexpr float kHierarchyRowsTop = 94.0f;
constexpr float kHierarchyRowPitch = 20.0f;
constexpr float kHierarchyFooterHeight = 22.0f;
constexpr std::size_t kMaxHierarchyNodes = 50000;

float HierarchyPanelLogicalHeight(int logicalHeight) {
    return std::max(220.0f, std::min(640.0f, float(logicalHeight) - 24.0f));
}

std::size_t HierarchyVisibleRowCount(int logicalHeight) {
    const float height = HierarchyPanelLogicalHeight(logicalHeight);
    const float available = height - kHierarchyRowsTop - kHierarchyFooterHeight - 8.0f;
    return std::size_t(std::max(1, int(available / kHierarchyRowPitch)));
}

std::string LowerAscii(std::string_view value) {
    std::string result(value);
    for (char& c : result) c = char(std::tolower(static_cast<unsigned char>(c)));
    return result;
}

std::string FormatScriptVariableValue(const script::ScriptVariableInfo& variable, u32 rawValue,
                                      script::VmAddr address) {
    const std::string type = LowerAscii(variable.typeName);
    char text[96] = {};
    if (type == "float") {
        float value = 0.0f;
        std::memcpy(&value, &rawValue, sizeof(value));
        std::snprintf(text, sizeof(text), "%.4g", double(value));
        return text;
    }
    if (type == "int") {
        std::snprintf(text, sizeof(text), "%d", static_cast<s32>(rawValue));
        return text;
    }
    if (type == "bool") return rawValue ? "true" : "false";
    if (type == "string") {
        std::string value;
        if (script::ReadVmString(rawValue, value, 512)) {
            std::string escaped = "\"";
            for (unsigned char character : value) {
                switch (character) {
                case '\n': escaped += "\\n"; break;
                case '\r': escaped += "\\r"; break;
                case '\t': escaped += "\\t"; break;
                case '\\': escaped += "\\\\"; break;
                case '\"': escaped += "\\\""; break;
                default: escaped.push_back(character >= 0x20 && character < 0x7F ? char(character) : '?'); break;
                }
            }
            escaped.push_back('\"');
            return escaped;
        }
    }
    if (variable.typeName == "FuPoint3") {
        u32 yBits = 0, zBits = 0;
        if (script::ReadVmU32(address + 4, yBits) && script::ReadVmU32(address + 8, zBits)) {
            float x = 0.0f, y = 0.0f, z = 0.0f;
            std::memcpy(&x, &rawValue, 4);
            std::memcpy(&y, &yBits, 4);
            std::memcpy(&z, &zBits, 4);
            std::snprintf(text, sizeof(text), "(%.3g, %.3g, %.3g)", double(x), double(y), double(z));
            return text;
        }
    }
    std::snprintf(text, sizeof(text), "0x%08X", rawValue);
    return text;
}

std::string DecodeScriptStringLiteral(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] != '\\' || i + 1 >= value.size()) {
            result.push_back(value[i]);
            continue;
        }
        const char escaped = value[++i];
        switch (escaped) {
        case 'n': result.push_back('\n'); break;
        case 'r': result.push_back('\r'); break;
        case 't': result.push_back('\t'); break;
        case '\\': result.push_back('\\'); break;
        case '"': result.push_back('"'); break;
        case 'x': {
            if (i + 2 < value.size()) {
                unsigned byte = 0;
                const std::string_view hex = value.substr(i + 1, 2);
                const auto parsed = std::from_chars(hex.data(), hex.data() + hex.size(), byte, 16);
                if (parsed.ec == std::errc{} && parsed.ptr == hex.data() + hex.size()) {
                    result.push_back(char(byte));
                    i += 2;
                    break;
                }
            }
            result += "\\x";
            break;
        }
        default:
            result.push_back(escaped);
            break;
        }
    }
    return result;
}

Vec3 ToVec3(const ni::NiPoint3& p) { return {p.x, p.y, p.z}; }

bool RaySphere(const Vec3& origin, const Vec3& direction, const ni::NiBound& bound, float& distance) {
    const Vec3 offset = Sub(origin, ToVec3(bound.center));
    const float b = Dot(offset, direction);
    const float c = Dot(offset, offset) - bound.radius * bound.radius;
    const float disc = b * b - c;
    if (!(bound.radius > 0.0f) || disc < 0.0f) return false;
    const float root = std::sqrt(disc);
    float t = -b - root;
    if (t < 0.0f) t = -b + root;
    if (t < 0.0f) return false;
    distance = t;
    return true;
}

bool RayTriangle(const Vec3& origin, const Vec3& direction, const Vec3& a, const Vec3& b,
                 const Vec3& c, float& distance) {
    const Vec3 e1 = Sub(b, a), e2 = Sub(c, a);
    const Vec3 p = Cross(direction, e2);
    const float det = Dot(e1, p);
    if (std::abs(det) < 1.0e-7f) return false;
    const float inv = 1.0f / det;
    const Vec3 tvec = Sub(origin, a);
    const float u = Dot(tvec, p) * inv;
    if (u < 0.0f || u > 1.0f) return false;
    const Vec3 q = Cross(tvec, e1);
    const float v = Dot(direction, q) * inv;
    if (v < 0.0f || u + v > 1.0f) return false;
    const float t = Dot(e2, q) * inv;
    if (t <= 0.001f) return false;
    distance = t;
    return true;
}

float Determinant3(const Vec3& a, const Vec3& b, const Vec3& c) { return Dot(a, Cross(b, c)); }
bool IntersectThreePlanes(const ni::NiPlane& a, const ni::NiPlane& b, const ni::NiPlane& c, Vec3& point) {
    const Vec3 n1 = ToVec3(a.normal), n2 = ToVec3(b.normal), n3 = ToVec3(c.normal);
    const float det = Determinant3(n1, n2, n3);
    if (std::abs(det) < 1.0e-6f) return false;
    point = Scale(Add(Add(Scale(Cross(n2, n3), a.constant), Scale(Cross(n3, n1), b.constant)),
                      Scale(Cross(n1, n2), c.constant)), 1.0f / det);
    return std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z);
}

std::string ShortText(std::string value, size_t maxChars) {
    for (char& c : value) if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    if (value.size() > maxChars) value.resize(maxChars > 3 ? maxChars - 3 : maxChars), value += "...";
    return value;
}

void SetControllerCycle(ni::NiAVObject* root, bool loop);
void SetSequencePreviewCycle(ni::NiSequence* sequence, bool loop);

}  // namespace

struct ViewerWindow::RenderResources {
    ni::NiPointer<ni::NiCamera> camera;
    ni::NiPointer<ni::NiRenderedTexture> target;
};

struct ViewerOverlaySceneData {
    struct Segment { Vec3 a, b; u32 color = kOverlayText; };
    struct Marker {
        std::string name;
        Vec3 position;
        ni::NiMatrix3 rotation;
        Vec3 size;
        float scale = 1.0f;
        u32 color = kOtherColor;
        u8 kind = 0;  // 0 trigger, 1 sphere, 2 entity, 3 link, 4 other
    };
    const game::LevelData* level = nullptr;
    const ni::NiAVObject* scene = nullptr;
    Uint64 builtAtNs = 0;
    size_t edgeSetCount = 0;
    std::vector<Segment> roomLines;
    std::vector<Segment> wallLines;
    std::vector<Segment> portalLines;
    std::vector<Segment> ledgeLines;
    std::vector<Marker> markers;
};

namespace {

void AddSegment(std::vector<ViewerOverlaySceneData::Segment>& out, Vec3 a, Vec3 b, u32 color) {
    if (std::isfinite(a.x) && std::isfinite(a.y) && std::isfinite(a.z) &&
        std::isfinite(b.x) && std::isfinite(b.y) && std::isfinite(b.z))
        out.push_back({a, b, color});
}

void BuildRoomDebugLines(const ni::NiRoom& room, ViewerOverlaySceneData& data) {
    std::vector<ni::NiPlane> planes;
    planes.reserve(room.list0.size());
    for (const auto& wallObject : room.list0) {
        const auto* wall = dynamic_cast<const ni::NiWall*>(wallObject.Get());
        if (!wall) continue;
        const ni::NiPlane& p = wall->worldPlane;
        bool duplicate = false;
        for (const auto& old : planes) {
            const float ndot = old.normal.x * p.normal.x + old.normal.y * p.normal.y + old.normal.z * p.normal.z;
            if (ndot > 0.9999f && std::abs(old.constant - p.constant) < 0.05f) { duplicate = true; break; }
        }
        if (!duplicate) planes.push_back(p);
    }
    if (planes.size() < 4 || planes.size() > 64) return;

    std::vector<Vec3> points;
    for (size_t i = 0; i < planes.size(); ++i)
        for (size_t j = i + 1; j < planes.size(); ++j)
            for (size_t k = j + 1; k < planes.size(); ++k) {
                Vec3 p;
                if (!IntersectThreePlanes(planes[i], planes[j], planes[k], p)) continue;
                bool inside = true;
                for (const auto& plane : planes) {
                    const Vec3 n = ToVec3(plane.normal);
                    if (Dot(n, p) - plane.constant < -0.01f) { inside = false; break; }
                }
                if (!inside) continue;
                bool duplicate = false;
                for (const Vec3& old : points)
                    if (std::max({std::abs(old.x - p.x), std::abs(old.y - p.y), std::abs(old.z - p.z)}) < 0.01f) {
                        duplicate = true; break;
                    }
                if (!duplicate && points.size() < 256) points.push_back(p);
            }

    for (const auto& plane : planes) {
        std::vector<Vec3> face;
        Vec3 centre{};
        const Vec3 n = Normalize(ToVec3(plane.normal));
        for (const Vec3& p : points) {
            if (std::abs(Dot(n, p) - plane.constant) <= 0.02f) {
                face.push_back(p);
                centre = Add(centre, p);
            }
        }
        if (face.size() < 3) continue;
        centre = Scale(centre, 1.0f / float(face.size()));
        const Vec3 ref = std::abs(n.x) < 0.9f ? Vec3{1, 0, 0} : Vec3{0, 1, 0};
        const Vec3 u = Normalize(Cross(n, ref));
        const Vec3 v = Cross(n, u);
        std::sort(face.begin(), face.end(), [&](const Vec3& a, const Vec3& b) {
            const Vec3 da = Sub(a, centre), db = Sub(b, centre);
            return std::atan2(Dot(da, v), Dot(da, u)) < std::atan2(Dot(db, v), Dot(db, u));
        });
        for (size_t q = 0; q < face.size(); ++q) {
            const Vec3 a = face[q], b = face[(q + 1) % face.size()];
            AddSegment(data.roomLines, a, b, kRoomColor);
            AddSegment(data.wallLines, a, b, kWallColor);
        }
        AddSegment(data.wallLines, centre, Add(centre, Scale(n, 24.0f)), kWallColor);
    }
}

void CollectViewerSceneNodes(ni::NiAVObject* object, ViewerOverlaySceneData& data, int depth, size_t& visited) {
    if (!object || depth > 96 || visited++ > 200000 || (object->flags & ni::kNiAVHidden)) return;
    if (const auto* portal = dynamic_cast<const ni::NiPortal*>(object)) {
        std::vector<Vec3> vertices;
        if (!portal->worldVertices.empty()) {
            vertices.reserve(portal->worldVertices.size());
            for (const auto& p : portal->worldVertices) vertices.push_back(ToVec3(p));
        } else {
            vertices.reserve(portal->vertices.size());
            for (const auto& p : portal->vertices) {
                const ni::NiPoint3 world = ni::TransformPointX87(portal->world.rotate, p, portal->world.scale,
                                                                 portal->world.translate);
                vertices.push_back(ToVec3(world));
            }
        }
        if (vertices.size() >= 3 && vertices.size() <= 128 && data.portalLines.size() < 30000)
            for (size_t i = 0; i < vertices.size(); ++i)
                AddSegment(data.portalLines, vertices[i], vertices[(i + 1) % vertices.size()], kPortalColor);
    }

    if (auto* markerNode = dynamic_cast<ni::NiUDSNode*>(object)) {
        const std::string& name = markerNode->name;
        const int kind = ClassifyViewerMarker(name);
        if (kind >= 0) {
            ViewerOverlaySceneData::Marker marker;
            marker.name = ShortText(name, 96);
            marker.position = ToVec3(markerNode->world.translate);
            marker.rotation = markerNode->world.rotate;
            marker.scale = markerNode->world.scale;
            marker.size = ToVec3(markerNode->velocity);
            marker.kind = kind;
            switch (kind) {
                case 0: marker.color = kTriggerColor; break;
                case 1: marker.color = kSphereColor; break;
                case 2: marker.color = kEntityColor; break;
                case 3: marker.color = kLinkColor; break;
                default: marker.color = kOtherColor; break;
            }
            if (data.markers.size() < 12000) data.markers.push_back(std::move(marker));
        }
    }

    if (auto* node = dynamic_cast<ni::NiNode*>(object)) {
        const auto& children = node->Children();
        if (auto* sw = dynamic_cast<ni::NiSwitchNode*>(node)) {
            if (sw->index >= 0 && size_t(sw->index) < children.size())
                CollectViewerSceneNodes(children[size_t(sw->index)].Get(), data, depth + 1, visited);
        } else {
            for (const auto& child : children) CollectViewerSceneNodes(child.Get(), data, depth + 1, visited);
        }
    }
}

void RebuildViewerSceneData(const game::LevelData* level, ni::NiAVObject* scene, ViewerOverlaySceneData& data) {
    data = ViewerOverlaySceneData{};
    data.level = level;
    data.scene = scene;
    data.builtAtNs = SDL_GetTicksNS();
    data.edgeSetCount = level ? level->edgeSets.size() : 0;
    if (!level || !scene) return;

    if (level->roomGroup) {
        for (const auto& room : level->roomGroup->roomList)
            if (room) BuildRoomDebugLines(*room, data);
    } else {
        // Some small test scenes have no room group; find any NiRoom nodes under the scene root.
        size_t visited = 0;
        std::function<void(ni::NiAVObject*, int)> findRooms = [&](ni::NiAVObject* object, int depth) {
            if (!object || depth > 96 || visited++ > 200000) return;
            if (auto* room = dynamic_cast<ni::NiRoom*>(object)) BuildRoomDebugLines(*room, data);
            if (auto* node = dynamic_cast<ni::NiNode*>(object))
                for (const auto& child : node->Children()) findRooms(child.Get(), depth + 1);
        };
        findRooms(scene, 0);
    }

    for (const auto& set : level->edgeSets) {
        if (!set) continue;
        for (const auto& edge : set->edges) {
            const u32 color = edge.active ? kLedgeColor : 0x657984FFu;
            AddSegment(data.ledgeLines, ToVec3(edge.p0), ToVec3(edge.p1), color);
        }
    }

    size_t visited = 0;
    CollectViewerSceneNodes(scene, data, 0, visited);
}

bool FindObjectByAddress(ni::NiAVObject* root, const ni::NiAVObject* wanted, int depth = 0) {
    if (!root || !wanted || depth > 96) return false;
    if (root == wanted) return true;
    if (auto* node = dynamic_cast<ni::NiNode*>(root))
        for (const auto& child : node->Children())
            if (FindObjectByAddress(child.Get(), wanted, depth + 1)) return true;
    return false;
}

struct ViewerPickVisibility {
    bool triggers = true;
    bool spheres = true;
    bool entities = true;
    bool links = true;
    bool otherMarkers = false;
};

bool MarkerLayerVisibleForPicking(int kind, const ViewerPickVisibility& visible) {
    switch (kind) {
        case 0: return visible.triggers;
        case 1: return visible.spheres;
        case 2: return visible.entities;
        case 3: return visible.links;
        case 4: return visible.otherMarkers;
        default: return false;
    }
}

struct ViewerGeometryCandidate {
    ni::NiGeometry* geometry = nullptr;
    float boundDistance = std::numeric_limits<float>::max();
    bool boundHit = false;
};

struct ViewerPickContext {
    Vec3 origin, direction;
    float nearestGeometryTriangle = std::numeric_limits<float>::max();
    float nearestGeometryBound = std::numeric_limits<float>::max();
    float nearestMarker = std::numeric_limits<float>::max();
    ni::NiAVObject* geometryTriangleObject = nullptr;
    ni::NiAVObject* geometryBoundObject = nullptr;
    ni::NiAVObject* markerObject = nullptr;
    u32 triangleTests = 0;
    std::vector<ViewerGeometryCandidate> geometryCandidates;
};

constexpr u32 kMaxPickTriangleTests = 2'000'000;

// Produces the same world-space positions used by NiXBoxRenderer: rigid vertices are transformed by the
// geometry's world transform; skinned vertices go through the renderer's existing SkinDeform routine.
// This shared helper is used by both mouse picking and the selected-mesh wireframe.
bool BuildGeometryWorldVertices(ni::NiGeometry& geometry, std::vector<Vec3>& worldVertices) {
    worldVertices.clear();
    ni::NiGeometryData* data = geometry.modelData.Get();
    if (!data || data->vertexCount < 3 || data->vertices.size() < data->vertexCount) return false;

    const std::size_t count = data->vertexCount;
    worldVertices.resize(count);
    bool deformedBySkin = false;
    if (geometry.skinInstance) {
        const ni::NiSkinInstance& skin = *geometry.skinInstance;
        if (skin.skinData && skin.rootParent && !skin.skinData->bones.empty() && !skin.bones.empty()) {
            std::vector<u8> deformed(count * 12, 0);
            render::nixbox::SkinDeform(skin, data->vertices.data(), nullptr, u32(count), deformed.data(), nullptr, 12);
            deformedBySkin = true;
            for (std::size_t i = 0; i < count; ++i) {
                float xyz[3]{};
                std::memcpy(xyz, deformed.data() + i * 12, sizeof(xyz));
                if (!std::isfinite(xyz[0]) || !std::isfinite(xyz[1]) || !std::isfinite(xyz[2])) {
                    deformedBySkin = false;
                    break;
                }
                worldVertices[i] = {xyz[0], xyz[1], xyz[2]};
            }
        }
    }
    // Some legacy NIFs carry a skin-instance link without a complete skin palette. In that case the renderer
    // displays the bind-pose mesh, so use the geometry's world transform rather than discarding its triangles.
    if (!deformedBySkin) {
        for (std::size_t i = 0; i < count; ++i) {
            const ni::NiPoint3 p = ni::TransformPointX87(geometry.world.rotate, data->vertices[i],
                                                         geometry.world.scale, geometry.world.translate);
            if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) {
                worldVertices.clear();
                return false;
            }
            worldVertices[i] = ToVec3(p);
        }
    }
    return true;
}

template <typename Fn>
bool ForEachGeometryTriangle(const ni::NiGeometryData& data, Fn&& fn) {
    if (const auto* shape = dynamic_cast<const ni::NiTriShapeData*>(&data)) {
        const auto& indices = shape->triangleList;
        const std::size_t count = indices.size();
        for (std::size_t i = 0; i + 2 < count; i += 3)
            if (!fn(indices[i], indices[i + 1], indices[i + 2])) return true;
        return true;
    }
    if (const auto* strips = dynamic_cast<const ni::NiTriStripsData*>(&data)) {
        const auto& indices = strips->stripLists;
        std::size_t offset = 0;
        for (u16 length : strips->stripLengths) {
            for (u32 i = 0; i + 2 < length && offset + i + 2 < indices.size(); ++i) {
                u16 a = indices[offset + i], b = indices[offset + i + 1], c = indices[offset + i + 2];
                if (i & 1) std::swap(a, b);
                if (!fn(a, b, c)) return true;
            }
            offset += length;
        }
        return true;
    }
    return false;
}

void CollectScenePickCandidates(ni::NiAVObject* object, ViewerPickContext& pick,
                                const ViewerPickVisibility& visibility, int depth = 0) {
    if (!object || depth > 128 || (object->flags & ni::kNiAVHidden)) return;
    if (auto* marker = dynamic_cast<ni::NiUDSNode*>(object)) {
        const int kind = ClassifyViewerMarker(marker->name);
        if (kind >= 0 && MarkerLayerVisibleForPicking(kind, visibility)) {
            const float radius = std::max(6.0f, std::max({std::abs(marker->velocity.x), std::abs(marker->velocity.y),
                                                          std::abs(marker->velocity.z)}) * std::max(marker->world.scale, 1.0f));
            const ni::NiBound bound{marker->world.translate, radius};
            float t = 0.0f;
            if (RaySphere(pick.origin, pick.direction, bound, t) && t < pick.nearestMarker) {
                pick.nearestMarker = t;
                pick.markerObject = marker;
            }
        }
    }
    if (auto* geometry = dynamic_cast<ni::NiGeometry*>(object)) {
        ViewerGeometryCandidate candidate;
        candidate.geometry = geometry;
        candidate.boundHit = geometry->worldBound.radius > 0.001f &&
                             RaySphere(pick.origin, pick.direction, geometry->worldBound, candidate.boundDistance);
        if (!candidate.boundHit) candidate.boundDistance = std::numeric_limits<float>::max();
        pick.geometryCandidates.push_back(candidate);
    }
    if (auto* node = dynamic_cast<ni::NiNode*>(object)) {
        const auto& children = node->Children();
        if (auto* sw = dynamic_cast<ni::NiSwitchNode*>(node)) {
            if (sw->index >= 0 && size_t(sw->index) < children.size())
                CollectScenePickCandidates(children[size_t(sw->index)].Get(), pick, visibility, depth + 1);
        } else {
            for (const auto& child : children) CollectScenePickCandidates(child.Get(), pick, visibility, depth + 1);
        }
    }
}

void TestGeometryPick(const ViewerGeometryCandidate& candidate, ViewerPickContext& pick) {
    ni::NiGeometry* geometry = candidate.geometry;
    if (!geometry) return;
    if (candidate.boundHit && candidate.boundDistance < pick.nearestGeometryBound) {
        pick.nearestGeometryBound = candidate.boundDistance;
        pick.geometryBoundObject = geometry;
    }

    ni::NiGeometryData* data = geometry->modelData.Get();
    if (!data) return;
    // If a confirmed, nearer triangle has already been hit, any geometry whose enclosing bound begins farther
    // away cannot replace it. Candidates without a usable bound are still tested.
    if (candidate.boundHit && candidate.boundDistance > pick.nearestGeometryTriangle) return;

    std::vector<Vec3> worldVertices;
    if (!BuildGeometryWorldVertices(*geometry, worldVertices)) return;
    bool hitTriangle = false;
    float nearest = pick.nearestGeometryTriangle;
    const bool supported = ForEachGeometryTriangle(*data, [&](u16 ia, u16 ib, u16 ic) {
        if (pick.triangleTests >= kMaxPickTriangleTests) return false;
        ++pick.triangleTests;
        if (ia >= worldVertices.size() || ib >= worldVertices.size() || ic >= worldVertices.size()) return true;
        float t = 0.0f;
        if (RayTriangle(pick.origin, pick.direction, worldVertices[ia], worldVertices[ib], worldVertices[ic], t) && t < nearest) {
            nearest = t;
            hitTriangle = true;
        }
        return true;
    });
    if (supported && hitTriangle && nearest < pick.nearestGeometryTriangle) {
        pick.nearestGeometryTriangle = nearest;
        pick.geometryTriangleObject = geometry;
    }
}

std::vector<std::string> DescribeSelectedObject(ni::NiAVObject* object) {
    std::vector<std::string> lines;
    if (!object) return lines;
    char b[192];
    lines.push_back(ShortText(std::string(object->ClassName()) + "  " +
                              (object->name.empty() ? "(UNNAMED)" : object->name), 40));
    std::string parents;
    const ni::NiAVObject* p = object->parent;
    for (int i = 0; p && i < 4; ++i, p = p->parent) {
        if (!parents.empty()) parents += " < ";
        parents += p->name.empty() ? std::string(p->ClassName()) : p->name;
    }
    lines.push_back("PARENT: " + ShortText(parents.empty() ? "(ROOT)" : parents, 34));
    std::snprintf(b, sizeof b, "FLAGS 0x%04X  SCALE %.3f", unsigned(object->flags), object->world.scale);
    lines.emplace_back(b);
    std::snprintf(b, sizeof b, "LOCAL  %.2f %.2f %.2f", object->local.translate.x, object->local.translate.y, object->local.translate.z);
    lines.emplace_back(b);
    std::snprintf(b, sizeof b, "WORLD  %.2f %.2f %.2f", object->world.translate.x, object->world.translate.y, object->world.translate.z);
    lines.emplace_back(b);
    std::snprintf(b, sizeof b, "BOUND  %.2f %.2f %.2f  R %.2f", object->worldBound.center.x,
                  object->worldBound.center.y, object->worldBound.center.z, object->worldBound.radius);
    lines.emplace_back(b);

    if (auto* wall = dynamic_cast<ni::NiWall*>(object)) {
        std::snprintf(b, sizeof b, "WALL PLANE N %.2f %.2f %.2f D %.2f", wall->worldPlane.normal.x,
                      wall->worldPlane.normal.y, wall->worldPlane.normal.z, wall->worldPlane.constant);
        lines.emplace_back(b);
    }
    if (auto* room = dynamic_cast<ni::NiRoom*>(object)) {
        std::snprintf(b, sizeof b, "ROOM WALLS %u FIXTURES %u", unsigned(room->list0.size()),
                      unsigned(room->fixtures.size()));
        lines.emplace_back(b);
    }
    if (auto* portal = dynamic_cast<ni::NiPortal*>(object)) {
        std::snprintf(b, sizeof b, "PORTAL VERTICES %u PLANES %u ADJOINER %s",
                      unsigned(portal->vertices.size()), unsigned(portal->worldPlanes.size()),
                      portal->adjoinerObject && !portal->adjoinerObject->name.empty() ? portal->adjoinerObject->name.c_str() : "NONE");
        lines.push_back(ShortText(b, 40));
    }
    if (auto* switchNode = dynamic_cast<ni::NiSwitchNode*>(object)) {
        const auto& children = switchNode->Children();
        std::snprintf(b, sizeof b, "SWITCH CHILD %d / %u", switchNode->index, unsigned(children.size()));
        lines.emplace_back(b);
    }
    if (auto* lod = dynamic_cast<ni::NiLODNode*>(object)) {
        std::snprintf(b, sizeof b, "LOD RANGES %u CENTER %.1f %.1f %.1f", unsigned(lod->ranges.size()),
                      lod->worldLodCenter.x, lod->worldLodCenter.y, lod->worldLodCenter.z);
        lines.emplace_back(b);
    }
    if (auto* marker = dynamic_cast<ni::NiUDSNode*>(object)) {
        std::snprintf(b, sizeof b, "MARKER SIZE %.2f %.2f %.2f", marker->velocity.x, marker->velocity.y, marker->velocity.z);
        lines.emplace_back(b);
    }

    if (auto* geometry = dynamic_cast<ni::NiGeometry*>(object)) {
        u32 vertices = geometry->modelData ? geometry->modelData->vertexCount : 0;
        u32 triangles = 0;
        if (auto* shape = geometry->modelData ? dynamic_cast<ni::NiTriShapeData*>(geometry->modelData.Get()) : nullptr)
            triangles = u32(shape->triangleList.size() / 3);
        else if (auto* strips = geometry->modelData ? dynamic_cast<ni::NiTriStripsData*>(geometry->modelData.Get()) : nullptr)
            triangles = strips->triangleCount;
        std::snprintf(b, sizeof b, "MESH  %u VERTICES  %u TRIANGLES", vertices, triangles);
        lines.emplace_back(b);

        ni::NiMaterialProperty* material = nullptr;
        ni::NiTexturingProperty* texturing = nullptr;
        if (geometry->propertyState) {
            material = dynamic_cast<ni::NiMaterialProperty*>(geometry->propertyState->slot[ni::NiPropertyState::kMaterial].Get());
            texturing = dynamic_cast<ni::NiTexturingProperty*>(geometry->propertyState->slot[ni::NiPropertyState::kTexturing].Get());
        }
        if (material) {
            std::snprintf(b, sizeof b, "DIFFUSE %.2f %.2f %.2f  A %.2f", material->diffuse.r,
                          material->diffuse.g, material->diffuse.b, material->alpha);
            lines.emplace_back(b);
            std::snprintf(b, sizeof b, "EMISSIVE %.2f %.2f %.2f  GLOSS %.1f", material->emissive.r,
                          material->emissive.g, material->emissive.b, material->shininess);
            lines.emplace_back(b);
        }
        if (texturing && texturing->HasMap(0) && texturing->maps.size()) {
            auto* texture = dynamic_cast<ni::NiSourceTexture*>(texturing->maps[0].textureObj.Get());
            if (texture) lines.push_back("TEXTURE: " + ShortText(texture->fileName.empty() ? "(EMBEDDED)" : texture->fileName, 34));
        }
    }

    std::string props;
    for (size_t i = 0; i < object->properties.size() && i < 5; ++i) {
        if (!object->properties[i]) continue;
        if (!props.empty()) props += ", ";
        props += object->properties[i]->ClassName();
    }
    if (!props.empty()) lines.push_back("PROPS: " + ShortText(props, 34));

    std::string extras;
    const ni::NiExtraData* extra = object->extraData.Get();
    for (int i = 0; extra && i < 4; ++i, extra = extra->nextData.Get()) {
        std::string value;
        if (auto* text = dynamic_cast<const ni::NiStringExtraData*>(extra)) value = text->string;
        else value = std::string(extra->ClassName());
        if (!extras.empty()) extras += ", ";
        extras += value;
    }
    if (!extras.empty()) lines.push_back("EXTRA: " + ShortText(extras, 34));

    std::string controllers;
    const ni::NiTimeController* controller = object->controller.Get();
    for (int i = 0; controller && i < 4; ++i, controller = controller->nextControllerPtr.Get()) {
        if (!controllers.empty()) controllers += ", ";
        controllers += controller->ClassName();
    }
    if (!controllers.empty()) lines.push_back("CTRL: " + ShortText(controllers, 34));

    const ni::NiAVObject* ancestor = object;
    while (ancestor && !dynamic_cast<const ni::NiRoom*>(ancestor)) ancestor = ancestor->parent;
    if (ancestor) lines.push_back("ROOM: " + ShortText(ancestor->name, 34));
    return lines;
}

}  // namespace


ViewerWindow::ViewerWindow() = default;
ViewerWindow::~ViewerWindow() {
    Shutdown();
    if (window_) SDL_DestroyWindow(window_);
}

void ViewerWindow::Shutdown() {
    StopAnimationPreview();
    animationEntries_.clear();
    animationEntriesDirty_ = true;
    if (window_ && (hierarchySearchFocused_ || scriptSearchFocused_)) SDL_StopTextInput(window_);
    if (window_ && rightDragging_) SDL_SetWindowRelativeMouseMode(window_, false);
    rightDragging_ = false;
    ClearMovementKeys();
    // Release the NiRenderedTexture while its renderer/device still exist; its renderer data is owned by the
    // NiXBoxRenderer and is purged through that renderer when the Ni object is released.
    resources_.reset();
    selectedObject_ = nullptr;
    selectionDetails_.clear();
    hierarchyEntries_.clear();
    hierarchyVisibleIndices_.clear();
    hierarchyExpanded_.clear();
    hierarchySearch_.clear();
    hierarchySearchFocused_ = false;
    hierarchyOpen_ = false;
    hierarchyRowsDirty_ = true;
    hierarchyRefreshPending_ = false;
    animationEntries_.clear();
    animationPanelOpen_ = false;
    animationEntriesDirty_ = true;
    selectionNeedsScriptUpdate_ = false;
    selectedScriptDebugInfo_.reset();
    scriptReferences_.clear();
    scriptReferenceScroll_ = 0;
    scriptCodeLines_.clear();
    scriptNavigationLine_ = static_cast<std::size_t>(-1);
    scriptSearch_.clear();
    scriptSearchFocused_ = false;
    scriptSearchInCode_ = false;
    scriptVisibleFunctions_.clear();
    scriptFunctionScroll_ = scriptCodeScroll_ = 0;
    selectedScriptFunction_ = static_cast<std::size_t>(-1);
    scriptFunctionCodeCache_.clear();
    scriptSceneObjectLookup_.clear();
    scriptSceneLookupScene_ = nullptr;
    scriptCodeLinks_.clear();
    preserveScriptFunctionOnObjectSelection_ = false;
    scriptPanelOpen_ = false;
    overlaySceneData_.reset();
    overlayPixels_.clear();
    if (device_) device_->DestroyAuxiliarySwapChain();
    renderer_ = nullptr;
    device_ = nullptr;
    initialized_ = false;
    open_ = false;
}

bool ViewerWindow::Create() {
    if (!Window::InitSdl()) return false;
    constexpr int kInitialWidth = 1280;
    constexpr int kInitialHeight = 720;
    const SDL_WindowFlags flags = SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN;
    window_ = SDL_CreateWindow("Futurama — Live D3D11 Scene Viewer", kInitialWidth, kInitialHeight, flags);
    if (!window_) {
        std::fprintf(stderr, "SDL_CreateWindow for the live viewer failed: %s\n", SDL_GetError());
        return false;
    }
    int width = 0, height = 0;
    SDL_GetWindowSizeInPixels(window_, &width, &height);
    pendingWidth_ = u32(std::max(width, 1));
    pendingHeight_ = u32(std::max(height, 1));
    open_ = true;
    UpdateTitle();
    return true;
}

bool ViewerWindow::Initialize(render::nixbox::NiXBoxRenderer& renderer,
                              render::xd3d::D3D11Device& device, std::string& error) {
    if (!window_ || initialized_) {
        error = "the live viewer window is not available or was already initialised";
        return false;
    }
    renderer_ = &renderer;
    device_ = &device;

    auto resources = std::make_unique<RenderResources>();
    // NiRenderedTexture currently uses the same power-of-two sizing contract as the game's own RTTs.
    // A 2:1 target keeps the auxiliary view reasonably wide while remaining independent of the window size.
    resources->target = ni::CreateRenderedTexture(1024, 512, &renderer);
    if (!resources->target) {
        error = "the D3D11 renderer could not create the viewer's 1024x512 render texture";
        renderer_ = nullptr;
        device_ = nullptr;
        return false;
    }
    resources->camera = new ni::NiCamera;
    resources->camera->renderer = &renderer;

    int width = 0, height = 0;
    SDL_GetWindowSizeInPixels(window_, &width, &height);
    pendingWidth_ = u32(std::max(width, 1));
    pendingHeight_ = u32(std::max(height, 1));
    if (!device.CreateAuxiliarySwapChain(NativeHandle(window_), pendingWidth_, pendingHeight_, error)) {
        renderer_ = nullptr;
        device_ = nullptr;
        return false;
    }
    resources_ = std::move(resources);
    UpdateCameraFrustum();
    initialized_ = true;
    SDL_ShowWindow(window_);
    UpdateTitle();
    return true;
}

void ViewerWindow::SetMovementKey(SDL_Scancode scancode, bool down) {
    switch (scancode) {
    case SDL_SCANCODE_W:
    case SDL_SCANCODE_UP: movement_.forward = down; break;
    case SDL_SCANCODE_S:
    case SDL_SCANCODE_DOWN: movement_.backward = down; break;
    case SDL_SCANCODE_A:
    case SDL_SCANCODE_LEFT: movement_.left = down; break;
    case SDL_SCANCODE_D:
    case SDL_SCANCODE_RIGHT: movement_.right = down; break;
    case SDL_SCANCODE_Q: movement_.down = down; break;
    case SDL_SCANCODE_E: movement_.up = down; break;
    case SDL_SCANCODE_LSHIFT:
    case SDL_SCANCODE_RSHIFT: movement_.boost = down; break;
    default: break;
    }
}

void ViewerWindow::ClearMovementKeys() {
    movement_ = {};
}

bool ViewerWindow::HandleEvent(const SDL_Event& event) {
    if (!window_) return false;
    const Uint32 id = SDL_GetWindowID(window_);
    switch (event.type) {
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        if (event.window.windowID != id) return false;
        if (rightDragging_) SDL_SetWindowRelativeMouseMode(window_, false);
        if (scriptVariableSplitterDragging_) SDL_CaptureMouse(false);
        scriptVariableSplitterDragging_ = false;
        if (hierarchySearchFocused_ || scriptSearchFocused_) SDL_StopTextInput(window_);
        hierarchySearchFocused_ = false;
        scriptSearchFocused_ = false;
        rightDragging_ = false;
        teleportHovered_ = false;
        ClearMovementKeys();
        open_ = false;
        SDL_HideWindow(window_);
        return true;

    case SDL_EVENT_WINDOW_FOCUS_LOST:
        if (event.window.windowID != id) return false;
        if (rightDragging_) SDL_SetWindowRelativeMouseMode(window_, false);
        rightDragging_ = false;
        if (scriptVariableSplitterDragging_) SDL_CaptureMouse(false);
        scriptVariableSplitterDragging_ = false;
        teleportHovered_ = false;
        if (hierarchySearchFocused_ || scriptSearchFocused_) SDL_StopTextInput(window_);
        hierarchySearchFocused_ = false;
        scriptSearchFocused_ = false;
        ClearMovementKeys();
        return true;

    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        if (event.window.windowID != id) return false;
        if (event.window.data1 > 0 && event.window.data2 > 0) {
            pendingWidth_ = u32(event.window.data1);
            pendingHeight_ = u32(event.window.data2);
            if (initialized_ && device_) device_->ResizeAuxiliarySwapChain(pendingWidth_, pendingHeight_);
        }
        return true;

    case SDL_EVENT_KEY_DOWN:
        if (event.key.windowID != id) return false;
        if (scriptSearchFocused_) {
            if (!event.key.repeat) {
                if (event.key.key == SDLK_BACKSPACE) {
                    if (!scriptSearch_.empty()) {
                        while (!scriptSearch_.empty()) {
                            const unsigned char last = static_cast<unsigned char>(scriptSearch_.back());
                            scriptSearch_.pop_back();
                            if ((last & 0xC0u) != 0x80u) break;
                        }
                        scriptFunctionScroll_ = 0;
                        RebuildScriptFunctionList();
                        overlayDirty_ = true;
                    }
                } else if (event.key.key == SDLK_RETURN || event.key.key == SDLK_KP_ENTER ||
                           event.key.key == SDLK_ESCAPE) {
                    SDL_StopTextInput(window_);
                    scriptSearchFocused_ = false;
                    overlayDirty_ = true;
                }
            }
            return true;
        }
        if (hierarchySearchFocused_) {
            if (!event.key.repeat) {
                if (event.key.key == SDLK_BACKSPACE) {
                    if (!hierarchySearch_.empty()) {
                        // Remove one UTF-8 code point, not merely its final continuation byte.
                        while (!hierarchySearch_.empty()) {
                            const unsigned char last = static_cast<unsigned char>(hierarchySearch_.back());
                            hierarchySearch_.pop_back();
                            if ((last & 0xC0u) != 0x80u) break;
                        }
                        hierarchyRowsDirty_ = true;
                        overlayDirty_ = true;
                    }
                } else if (event.key.key == SDLK_RETURN || event.key.key == SDLK_KP_ENTER) {
                    if (!hierarchySearch_.empty()) {
                        const std::string query = LowerAscii(hierarchySearch_);
                        for (const auto& entry : hierarchyEntries_) {
                            if (entry.object && entry.searchText.find(query) != std::string::npos) {
                                SetSelectedObject(entry.object.Get());
                                lastSelectionValidationNs_ = SDL_GetTicksNS();
                                break;
                            }
                        }
                    }
                    SDL_StopTextInput(window_);
                    hierarchySearchFocused_ = false;
                } else if (event.key.key == SDLK_ESCAPE) {
                    SDL_StopTextInput(window_);
                    hierarchySearchFocused_ = false;
                    if (hierarchySearch_.empty()) hierarchyOpen_ = false;
                }
            }
            return true;
        }
        SetMovementKey(event.key.scancode, true);
        if (!event.key.repeat) {
            switch (event.key.key) {
            case SDLK_SPACE:
                if (animationPreviewActive_) {
                    animationPreviewPlaying_ = !animationPreviewPlaying_;
                    animationPreviewLastUpdateNs_ = SDL_GetTicksNS();
                    overlayDirty_ = true;
                } else {
                    paused_ = !paused_;
                    UpdateTitle();
                }
                break;
            case SDLK_G:
                wireframe_ = !wireframe_;
                UpdateTitle();
                break;
            case SDLK_L:
                lighting_ = !lighting_;
                UpdateTitle();
                break;
            case SDLK_F:
            case SDLK_HOME:
                FrameScene(animationPreviewActive_ ? animationPreviewScene_.Get() : lastScene_);
                UpdateTitle();
                overlayDirty_ = true;
                break;
            case SDLK_P:
                TeleportToPlayer();
                break;
            case SDLK_LEFTBRACKET:
                verticalFovDegrees_ = std::max(10.0f, verticalFovDegrees_ - 2.0f);
                UpdateCameraFrustum();
                UpdateTitle();
                break;
            case SDLK_RIGHTBRACKET:
                verticalFovDegrees_ = std::min(120.0f, verticalFovDegrees_ + 2.0f);
                UpdateCameraFrustum();
                UpdateTitle();
                break;
            case SDLK_O:
                FocusSelection();
                break;
            case SDLK_H:
                hierarchyOpen_ = !hierarchyOpen_;
                if (hierarchyOpen_ && hierarchyEntries_.empty()) hierarchyRefreshPending_ = true;
                if (!hierarchyOpen_ && hierarchySearchFocused_) {
                    SDL_StopTextInput(window_);
                    hierarchySearchFocused_ = false;
                }
                overlayDirty_ = true;
                break;
            case SDLK_R:
                if (hierarchyOpen_) hierarchyRefreshPending_ = true;
                break;
            case SDLK_V:
                scriptPanelOpen_ = !scriptPanelOpen_;
                if (scriptPanelOpen_) {
                    RebuildScriptFunctionList();
                    FocusLastScriptTracepoint();
                }
                overlayDirty_ = true;
                break;
            case SDLK_N:
                if (hierarchyOpen_) hierarchyOpen_ = false;
                animationPanelOpen_ = !animationPanelOpen_;
                if (animationPanelOpen_) animationEntriesDirty_ = true;
                overlayDirty_ = true;
                break;
            case SDLK_J:
                if (animationPanelOpen_) StartAnimationPreview(selectedAnimationEntry_);
                break;
            case SDLK_K:
                if (animationPreviewActive_) {
                    animationPreviewPlaying_ = !animationPreviewPlaying_;
                    animationPreviewLastUpdateNs_ = SDL_GetTicksNS();
                    overlayDirty_ = true;
                }
                break;
            case SDLK_T:
                animationPreviewLoop_ = !animationPreviewLoop_;
                if (animationPreviewActive_) {
                    if (animationPreviewSequence_) SetSequencePreviewCycle(animationPreviewSequence_.Get(), animationPreviewLoop_);
                    else if (animationPreviewObject_) SetControllerCycle(animationPreviewObject_.Get(), animationPreviewLoop_);
                }
                overlayDirty_ = true;
                break;
            case SDLK_MINUS:
                animationPreviewSpeed_ = std::max(0.1f, animationPreviewSpeed_ * 0.5f);
                overlayDirty_ = true;
                break;
            case SDLK_EQUALS:
                animationPreviewSpeed_ = std::min(8.0f, animationPreviewSpeed_ * 2.0f);
                overlayDirty_ = true;
                break;
            case SDLK_BACKSPACE:
                if (animationPreviewActive_) {
                    animationPreviewTime_ = 0.0f;
                    animationPreviewPlaying_ = false;
                    animationPreviewLastUpdateNs_ = SDL_GetTicksNS();
                    overlayDirty_ = true;
                }
                break;
            case SDLK_PAGEUP:
                if (scriptPanelOpen_) {
                    const std::size_t pageLines = ScriptCodeVisibleRows(window_);
                    scriptCodeScroll_ = scriptCodeScroll_ > pageLines ? scriptCodeScroll_ - pageLines : 0;
                    overlayDirty_ = true;
                }
                break;
            case SDLK_PAGEDOWN:
                if (scriptPanelOpen_) {
                    const std::size_t pageLines = ScriptCodeVisibleRows(window_);
                    const std::size_t maxScroll = scriptCodeLines_.size() > pageLines
                        ? scriptCodeLines_.size() - pageLines : 0;
                    scriptCodeScroll_ = std::min(scriptCodeScroll_ + pageLines, maxScroll);
                    overlayDirty_ = true;
                }
                break;
            case SDLK_1: showObjectPicking_ = !showObjectPicking_; overlayDirty_ = true; break;
            case SDLK_2: showTriggers_ = !showTriggers_; overlayDirty_ = true; overlaySceneData_.reset(); break;
            case SDLK_3: showSpheres_ = !showSpheres_; overlayDirty_ = true; overlaySceneData_.reset(); break;
            case SDLK_4: showEntities_ = !showEntities_; overlayDirty_ = true; overlaySceneData_.reset(); break;
            case SDLK_5: showLinks_ = !showLinks_; overlayDirty_ = true; overlaySceneData_.reset(); break;
            case SDLK_6: showOtherMarkers_ = !showOtherMarkers_; overlayDirty_ = true; overlaySceneData_.reset(); break;
            case SDLK_7: showRooms_ = !showRooms_; overlayDirty_ = true; overlaySceneData_.reset(); break;
            case SDLK_8: showWalls_ = !showWalls_; overlayDirty_ = true; overlaySceneData_.reset(); break;
            case SDLK_9: showPortals_ = !showPortals_; overlayDirty_ = true; overlaySceneData_.reset(); break;
            case SDLK_0: showLedges_ = !showLedges_; overlayDirty_ = true; overlaySceneData_.reset(); break;
            case SDLK_ESCAPE:
                if (animationPreviewActive_) {
                    StopAnimationPreview();
                } else if (animationPanelOpen_) {
                    animationPanelOpen_ = false;
                    overlayDirty_ = true;
                } else if (scriptPanelOpen_) {
                    scriptPanelOpen_ = false;
                    overlayDirty_ = true;
                } else if (hierarchyOpen_) {
                    hierarchyOpen_ = false;
                    overlayDirty_ = true;
                } else {
                    ClearSelection();
                    if (rightDragging_) SDL_SetWindowRelativeMouseMode(window_, false);
                    rightDragging_ = false;
                    ClearMovementKeys();
                }
                break;
            default:
                break;
            }
        }
        return true;

    case SDL_EVENT_TEXT_INPUT:
        if (event.text.windowID != id) return false;
        if (scriptSearchFocused_) {
            if (event.text.text && event.text.text[0]) {
                const std::string_view incoming(event.text.text);
                for (unsigned char ch : incoming) {
                    if (ch < 0x20 || ch == 0x7F) continue;
                    if (scriptSearch_.size() + 1 > 96) break;
                    scriptSearch_.push_back(char(ch));
                }
                scriptFunctionScroll_ = 0;
                RebuildScriptFunctionList();
                overlayDirty_ = true;
            }
            return true;
        }
        if (!hierarchySearchFocused_) return false;
        if (event.text.text && event.text.text[0]) {
            const std::string_view incoming(event.text.text);
            for (unsigned char ch : incoming) {
                if (ch < 0x20 || ch == 0x7F) continue;
                if (hierarchySearch_.size() + 1 > 96) break;
                hierarchySearch_.push_back(char(ch));
            }
            hierarchyScroll_ = 0;
            hierarchyRowsDirty_ = true;
            overlayDirty_ = true;
        }
        return true;

    case SDL_EVENT_KEY_UP:
        if (event.key.windowID != id) return false;
        SetMovementKey(event.key.scancode, false);
        return true;

    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        if (event.button.windowID != id) return false;
        if (event.button.button == SDL_BUTTON_LEFT) {
            const float x = float(event.button.x), y = float(event.button.y);
            if (IsTeleportButtonHit(x, y)) {
                TeleportToPlayer();
                return true;
            }
            if (BeginScriptVariableSplitterDrag(x, y)) return true;
            if (HandleLayerClick(x, y)) return true;
            if (!animationPreviewActive_ && showObjectPicking_) QueuePick(x, y);
            return true;
        }
        if (event.button.button == SDL_BUTTON_RIGHT) {
            if (hierarchySearchFocused_ || scriptSearchFocused_) {
                SDL_StopTextInput(window_);
                hierarchySearchFocused_ = false;
                scriptSearchFocused_ = false;
            }
            if (HandleScriptPanelRightClick(float(event.button.x), float(event.button.y))) return true;
            rightDragging_ = true;
            SDL_SetWindowRelativeMouseMode(window_, true);
        }
        return true;

    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (event.button.windowID != id) return false;
        if (event.button.button == SDL_BUTTON_LEFT && scriptVariableSplitterDragging_) {
            SDL_CaptureMouse(false);
            scriptVariableSplitterDragging_ = false;
            overlayDirty_ = true;
            return true;
        }
        if (event.button.button == SDL_BUTTON_RIGHT) {
            rightDragging_ = false;
            SDL_SetWindowRelativeMouseMode(window_, false);
        }
        return true;

    case SDL_EVENT_MOUSE_MOTION:
        if (event.motion.windowID != id) return false;
        if (scriptVariableSplitterDragging_) {
            int logicalWidth = 0, logicalHeight = 0;
            SDL_GetWindowSize(window_, &logicalWidth, &logicalHeight);
            const float panelW = std::max(300.0f, float(logicalWidth) - 456.0f);
            const float listW = std::min(190.0f, panelW * 0.34f);
            // Moving the divider left increases the inspector width; xrel is in window coordinates
            // and remains correct even if the pointer briefly leaves the narrow splitter hit zone.
            const float requestedWidth = scriptVariablePanelWidth_ - float(event.motion.xrel);
            const float nextWidth = ScriptVariableInspectorWidth(panelW, listW, requestedWidth);
            if (std::abs(nextWidth - scriptVariablePanelWidth_) > 0.5f) {
                scriptVariablePanelWidth_ = nextWidth;
                overlayDirty_ = true;
            }
            return true;
        }
        if (rightDragging_) {
            constexpr float kMouseSensitivity = 0.15f * 0.01745329251994329577f;
            yaw_ -= event.motion.xrel * kMouseSensitivity;
            pitch_ = std::clamp(pitch_ - event.motion.yrel * kMouseSensitivity,
                                -1.56079632679f, 1.56079632679f);
        } else {
            const bool hovered = IsTeleportButtonHit(float(event.motion.x), float(event.motion.y));
            if (hovered != teleportHovered_) {
                teleportHovered_ = hovered;
                UpdateTitle();
            }
        }
        return true;

    case SDL_EVENT_MOUSE_WHEEL:
        if (event.wheel.windowID != id) return false;
        {
            float wheelY = event.wheel.y;
            if (event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) wheelY = -wheelY;
            int logicalWidth = 0, logicalHeight = 0;
            SDL_GetWindowSize(window_, &logicalWidth, &logicalHeight);
            const float rightX = float(logicalWidth) - kHierarchyPanelWidth - 12.0f;
            const float panelH = HierarchyPanelLogicalHeight(logicalHeight);
            const float objectInspectorBottom = 12.0f + 470.0f;
            const float scriptReferenceRowsY = 12.0f + kInspectorScriptReferenceRowsTop;
            const bool overScriptReferences = !hierarchyOpen_ && !animationPanelOpen_ &&
                event.wheel.mouse_x >= rightX && event.wheel.mouse_x < rightX + kHierarchyPanelWidth &&
                event.wheel.mouse_y >= scriptReferenceRowsY &&
                event.wheel.mouse_y < scriptReferenceRowsY +
                    kInspectorScriptReferenceVisibleRows * kInspectorScriptReferenceRowPitch &&
                event.wheel.mouse_y < objectInspectorBottom - kInspectorAnimationButtonBottomInset;
            const bool overHierarchyRows = hierarchyOpen_ &&
                event.wheel.mouse_x >= rightX && event.wheel.mouse_x < rightX + kHierarchyPanelWidth &&
                event.wheel.mouse_y >= kHierarchyPanelTop + kHierarchyRowsTop &&
                event.wheel.mouse_y < kHierarchyPanelTop + panelH - kHierarchyFooterHeight;
            const float scriptPanelH = ScriptPanelLogicalHeight(logicalHeight);
            const float scriptPanelY = float(logicalHeight) - scriptPanelH - 12.0f;
            const float scriptPanelX = 12.0f;
            const float scriptPanelW = std::max(300.0f, float(logicalWidth) - 456.0f);
            const float scriptListX = scriptPanelX + 8.0f;
            const float scriptListW = std::min(190.0f, scriptPanelW * 0.34f);
            const float scriptColumnsY = scriptPanelY + kScriptPanelHeaderHeight + kScriptPanelTopPadding +
                                         kScriptSearchHeight + kScriptSearchToColumnsGap;
            const float scriptRowsY = scriptColumnsY + kScriptColumnHeaderHeight;
            const float scriptFooterY = scriptPanelY + scriptPanelH - kScriptPanelBottomPadding;
            const bool showScriptVariables = scriptPanelW >= 650.0f;
            const float scriptVariablesW = showScriptVariables
                ? ScriptVariableInspectorWidth(scriptPanelW, scriptListW, scriptVariablePanelWidth_) : 0.0f;
            const float scriptVariablesX = scriptPanelX + scriptPanelW - scriptVariablesW - 8.0f;
            const float scriptCodeX = scriptListX + scriptListW + 12.0f;
            const float scriptCodeRight = showScriptVariables ? scriptVariablesX - 10.0f : scriptPanelX + scriptPanelW - 8.0f;
            const bool overScriptPanel = scriptPanelOpen_ &&
                event.wheel.mouse_x >= scriptPanelX && event.wheel.mouse_x < scriptPanelX + scriptPanelW &&
                event.wheel.mouse_y >= scriptPanelY && event.wheel.mouse_y < scriptPanelY + scriptPanelH;
            const bool overScriptFunctionRows = overScriptPanel &&
                event.wheel.mouse_x >= scriptListX && event.wheel.mouse_x < scriptListX + scriptListW &&
                event.wheel.mouse_y >= scriptRowsY && event.wheel.mouse_y < scriptFooterY;
            const bool overScriptVariables = overScriptPanel && showScriptVariables &&
                event.wheel.mouse_x >= scriptVariablesX && event.wheel.mouse_x < scriptVariablesX + scriptVariablesW &&
                event.wheel.mouse_y >= scriptRowsY && event.wheel.mouse_y < scriptFooterY;
            const bool overScriptCode = overScriptPanel && event.wheel.mouse_x >= scriptCodeX &&
                event.wheel.mouse_x < scriptCodeRight && event.wheel.mouse_y >= scriptRowsY &&
                event.wheel.mouse_y < scriptFooterY;
            const float animationPanelX = float(logicalWidth) - 420.0f - 12.0f;
            const float animationPanelH = animationPanelOpen_ ? std::min(620.0f, std::max(470.0f, float(logicalHeight) - 24.0f)) : 470.0f;
            const float animationRowsTop = 12.0f + 182.0f;
            const float animationControlsTop = 12.0f + animationPanelH - 76.0f;
            const bool overAnimationRows = animationPanelOpen_ && !hierarchyOpen_ &&
                event.wheel.mouse_x >= animationPanelX && event.wheel.mouse_x < animationPanelX + 420.0f &&
                event.wheel.mouse_y >= animationRowsTop && event.wheel.mouse_y < animationControlsTop - 32.0f;
            if (overScriptReferences) {
                const std::size_t maxScroll = scriptReferences_.size() > kInspectorScriptReferenceVisibleRows
                    ? scriptReferences_.size() - kInspectorScriptReferenceVisibleRows : 0;
                const std::size_t steps = std::size_t(std::max(1.0f, std::ceil(std::abs(wheelY) * 3.0f)));
                if (wheelY > 0.0f) scriptReferenceScroll_ = scriptReferenceScroll_ > steps
                    ? scriptReferenceScroll_ - steps : 0;
                else if (wheelY < 0.0f) scriptReferenceScroll_ =
                    std::min(scriptReferenceScroll_ + steps, maxScroll);
                overlayDirty_ = true;
            } else if (overHierarchyRows) {
                const std::size_t visibleRows = HierarchyVisibleRowCount(logicalHeight);
                const std::size_t maxScroll = hierarchyVisibleIndices_.size() > visibleRows
                    ? hierarchyVisibleIndices_.size() - visibleRows : 0;
                if (wheelY > 0.0f) hierarchyScroll_ = hierarchyScroll_ > 3 ? hierarchyScroll_ - 3 : 0;
                else if (wheelY < 0.0f) hierarchyScroll_ = std::min(hierarchyScroll_ + 3, maxScroll);
                overlayDirty_ = true;
            } else if (overScriptFunctionRows) {
                const std::size_t visibleRows = ScriptFunctionVisibleRows(logicalHeight);
                const std::size_t maxScroll = scriptVisibleFunctions_.size() > visibleRows
                    ? scriptVisibleFunctions_.size() - visibleRows : 0;
                const std::size_t steps = std::size_t(std::max(1.0f, std::ceil(std::abs(wheelY) * 3.0f)));
                if (wheelY > 0.0f) scriptFunctionScroll_ = scriptFunctionScroll_ > steps ? scriptFunctionScroll_ - steps : 0;
                else if (wheelY < 0.0f) scriptFunctionScroll_ = std::min(scriptFunctionScroll_ + steps, maxScroll);
                overlayDirty_ = true;
            } else if (overScriptCode) {
                const std::size_t visibleRows = ScriptCodeVisibleRows(window_);
                const std::size_t maxScroll = scriptCodeLines_.size() > visibleRows
                    ? scriptCodeLines_.size() - visibleRows : 0;
                const std::size_t steps = std::size_t(std::max(1.0f, std::ceil(std::abs(wheelY) * 3.0f)));
                if (wheelY > 0.0f) scriptCodeScroll_ = scriptCodeScroll_ > steps ? scriptCodeScroll_ - steps : 0;
                else if (wheelY < 0.0f) scriptCodeScroll_ = std::min(scriptCodeScroll_ + steps, maxScroll);
                overlayDirty_ = true;
            } else if (overScriptVariables) {
                const std::size_t visibleRows = ScriptFunctionVisibleRows(logicalHeight);
                const std::size_t maxScroll = scriptVariableDisplayRows_.size() > visibleRows
                    ? scriptVariableDisplayRows_.size() - visibleRows : 0;
                const std::size_t steps = std::size_t(std::max(1.0f, std::ceil(std::abs(wheelY) * 3.0f)));
                if (wheelY > 0.0f) scriptVariableScroll_ = scriptVariableScroll_ > steps
                    ? scriptVariableScroll_ - steps : 0;
                else if (wheelY < 0.0f) scriptVariableScroll_ = std::min(scriptVariableScroll_ + steps, maxScroll);
                overlayDirty_ = true;
            } else if (overScriptPanel) {
                // The script toolbar and footer consume wheel input without changing the camera speed.
                overlayDirty_ = true;
            } else if (overAnimationRows) {
                const std::size_t visibleRows = std::max<std::size_t>(1, std::size_t((animationPanelH - 290.0f) / 22.0f));
                const std::size_t maxScroll = animationEntries_.size() > visibleRows ? animationEntries_.size() - visibleRows : 0;
                if (wheelY > 0.0f) animationScroll_ = animationScroll_ > 3 ? animationScroll_ - 3 : 0;
                else if (wheelY < 0.0f) animationScroll_ = std::min(animationScroll_ + 3, maxScroll);
                overlayDirty_ = true;
            } else {
                if (wheelY > 0.0f) moveSpeed_ *= std::pow(1.15f, wheelY);
                else if (wheelY < 0.0f) moveSpeed_ /= std::pow(1.15f, -wheelY);
                moveSpeed_ = std::clamp(moveSpeed_, 0.001f, 1.0e7f);
            }
        }
        return true;

    default:
        return false;
    }
}

void ViewerWindow::LookAt(float targetX, float targetY, float targetZ) {
    const Vec3 position{cameraPosition_[0], cameraPosition_[1], cameraPosition_[2]};
    const Vec3 target{targetX, targetY, targetZ};
    const Vec3 direction = Normalize(Sub(target, position));
    yaw_ = std::atan2(-direction.x, -direction.z);
    pitch_ = std::asin(std::clamp(direction.y, -1.0f, 1.0f));
    pitch_ = std::clamp(pitch_, -1.56079632679f, 1.56079632679f);
}

void ViewerWindow::UpdateCameraFrustum() {
    if (!resources_ || !resources_->camera) return;

    // Keep the clipping range proportional to the active scene rather than using a fixed 100,000-unit far
    // plane. NiCamera::SetFrustum clamps near to max(0.1, far / 10000), so the old fixed far plane forced
    // the near plane to 10 units and visibly sliced nearby geometry. A scene-relative far range of 6x the
    // scene diameter keeps useful level geometry visible while bringing the near plane much closer.
    constexpr float kDegreesToRadians = 0.01745329251994329577f;
    constexpr float kAspect = 2.0f;  // NiRenderedTexture is 1024x512; PresentAuxiliary aspect-fits it.
    farClip_ = std::clamp(sceneScale_ * 6.0f, 1000.0f, 100000.0f);
    nearClip_ = std::max(0.1f, farClip_ / 10000.0f);

    const float verticalFov = verticalFovDegrees_ * kDegreesToRadians;
    const float halfHeight = std::tan(verticalFov * 0.5f) * nearClip_;
    const float halfWidth = halfHeight * kAspect;
    const float frustum[6] = {-halfWidth, halfWidth, halfHeight, -halfHeight, nearClip_, farClip_};
    resources_->camera->SetFrustum(frustum);
}

void ViewerWindow::FrameScene(ni::NiAVObject* scene) {
    if (!scene) return;
    const ni::NiBound& bound = scene->worldBound;
    const Vec3 center{bound.center.x, bound.center.y, bound.center.z};
    const float radius = std::clamp(bound.radius, 10.0f, 100000.0f);
    cameraPosition_[0] = center.x + radius * 1.7f;
    cameraPosition_[1] = center.y + radius * 1.1f;
    cameraPosition_[2] = center.z + radius * 1.7f;
    sceneScale_ = radius * 2.0f;
    UpdateCameraFrustum();
    moveSpeed_ = std::clamp(radius * 0.18f, 1.0f, 1.0e7f);
    LookAt(center.x, center.y, center.z);
    lastCameraUpdateNs_ = SDL_GetTicksNS();
}

bool ViewerWindow::IsTeleportButtonHit(float x, float y) const {
    return x >= kTeleportButtonX && x < kTeleportButtonX + kTeleportButtonWidth &&
           y >= kTeleportButtonY && y < kTeleportButtonY + kTeleportButtonHeight;
}

void ViewerWindow::TeleportToPlayer() {
    if (!playerAvailable_) return;
    if (animationPreviewActive_) StopAnimationPreview();
    paused_ = false;  // a teleport should immediately show the new viewpoint even after geometry collection was paused

    // Character rotation column 0 is the player's forward direction (the game's camera YawFrame uses it).
    Vec3 forward{playerForward_[0], 0.0f, playerForward_[2]};
    if (Dot(forward, forward) < 1.0e-8f) forward = {1.0f, 0.0f, 0.0f};
    forward = Normalize(forward);

    // Use the character's own camera tuning values, but move slightly farther back and higher than the gameplay
    // camera so the player and nearby level geometry remain visible in the free-fly view.
    const float configuredDistance = std::isfinite(playerCameraDistance_) ? playerCameraDistance_ : 15.0f;
    const float configuredHeight = std::isfinite(playerCameraHeight_) ? playerCameraHeight_ : 6.5f;
    const float distance = std::clamp(configuredDistance * 2.0f, 8.0f, 300.0f);
    const float height = std::clamp(configuredHeight * 1.5f, 4.0f, 120.0f);
    cameraPosition_[0] = playerPosition_[0] - forward.x * distance;
    cameraPosition_[1] = playerPosition_[1] + height;
    cameraPosition_[2] = playerPosition_[2] - forward.z * distance;

    const float lookAtHeight = std::isfinite(playerLookAtHeight_) ? playerLookAtHeight_ : 3.5f;
    LookAt(playerPosition_[0], playerPosition_[1] + lookAtHeight, playerPosition_[2]);
    sceneScale_ = std::max(distance * 40.0f, 500.0f);
    UpdateCameraFrustum();
    moveSpeed_ = std::clamp(distance * 0.75f, 4.0f, 1000.0f);
    lastCameraUpdateNs_ = SDL_GetTicksNS();
    UpdateCameraTransform();
    UpdateTitle();
}

void ViewerWindow::UpdateCameraMovement() {
    const Uint64 nowNs = SDL_GetTicksNS();
    float deltaSeconds = 0.0f;
    if (lastCameraUpdateNs_ != 0 && nowNs >= lastCameraUpdateNs_) {
        deltaSeconds = static_cast<float>(nowNs - lastCameraUpdateNs_) * 1.0e-9f;
        deltaSeconds = std::clamp(deltaSeconds, 0.0f, 0.1f);
    }
    lastCameraUpdateNs_ = nowNs;
    if (deltaSeconds <= 0.0f) return;

    const Vec3 forward = CameraForward(yaw_, pitch_);
    const Vec3 right = Normalize(Cross(forward, {0.0f, 1.0f, 0.0f}));
    Vec3 movement{};
    if (movement_.forward) movement = Add(movement, forward);
    if (movement_.backward) movement = Sub(movement, forward);
    if (movement_.right) movement = Add(movement, right);
    if (movement_.left) movement = Sub(movement, right);
    if (movement_.up) movement.y += 1.0f;
    if (movement_.down) movement.y -= 1.0f;
    if (Dot(movement, movement) > 1.0e-12f) {
        const float speed = moveSpeed_ * (movement_.boost ? boostMultiplier_ : 1.0f);
        const Vec3 offset = Scale(Normalize(movement), speed * deltaSeconds);
        cameraPosition_[0] += offset.x;
        cameraPosition_[1] += offset.y;
        cameraPosition_[2] += offset.z;
    }
}

void ViewerWindow::UpdateCameraTransform() {
    if (!resources_ || !resources_->camera) return;
    const Vec3 forward = Normalize(CameraForward(yaw_, pitch_));
    const Vec3 right = Normalize(Cross(forward, {0.0f, 1.0f, 0.0f}));
    const Vec3 up = Normalize(Cross(right, forward));
    ni::NiCamera& camera = *resources_->camera;
    // NiCamera's local +X axis is forward, +Y is up, and +Z is right. NiMatrix3 stores these as columns.
    camera.local.rotate.m[0][0] = forward.x;
    camera.local.rotate.m[1][0] = forward.y;
    camera.local.rotate.m[2][0] = forward.z;
    camera.local.rotate.m[0][1] = up.x;
    camera.local.rotate.m[1][1] = up.y;
    camera.local.rotate.m[2][1] = up.z;
    camera.local.rotate.m[0][2] = right.x;
    camera.local.rotate.m[1][2] = right.y;
    camera.local.rotate.m[2][2] = right.z;
    camera.local.translate = {cameraPosition_[0], cameraPosition_[1], cameraPosition_[2]};
    camera.UpdateWorldData();
}

void ViewerWindow::UpdateTitle() {
    if (!window_) return;
    std::string title = "Futurama — Live D3D11 Scene Viewer";
    if (lastScene_ && !lastScene_->name.empty()) title += " | " + lastScene_->name;
    title += paused_ ? " | Paused" : " | Live";
    title += wireframe_ ? " | Wireframe" : "";
    title += lighting_ ? " | Lighting" : " | Unlit";
    char cameraInfo[160];
    std::snprintf(cameraInfo, sizeof cameraInfo, " | FOV: %.0f deg  Clip: %.2f..%.0f  [ ]: FOV",
                  verticalFovDegrees_, nearClip_, farClip_);
    title += cameraInfo;
    title += playerAvailable_ ? " | Click Teleport to Player / P" : " | Player unavailable";
    title += " | RMB: look  WASD/arrows: move  Q/E: up/down  Shift: boost  Wheel: speed  F: frame  P: player  O: focus  H: hierarchy  R: tree  V: scripts  N: animations  J: preview  K/Space: play  T: loop  -/=: speed  1-0: layers";
    SDL_SetWindowTitle(window_, title.c_str());
}

void ViewerWindow::QueuePick(float x, float y) {
    pendingPickX_ = x;
    pendingPickY_ = y;
    pendingPick_ = true;
}

void ViewerWindow::SetSelectedObject(ni::NiAVObject* object, bool preserveScriptFunction) {
    if (selectedObject_.Get() == object) return;
    if (animationPreviewActive_) StopAnimationPreview();
    selectedObject_ = object;
    animationEntriesDirty_ = true;
    selectionDetails_.clear();
    selectionDetailsUpdatedNs_ = 0;
    scriptReferences_.clear();
    scriptReferenceScroll_ = 0;
    selectionNeedsScriptUpdate_ = object != nullptr;
    preserveScriptFunctionOnObjectSelection_ = preserveScriptFunction;
    RebuildScriptFunctionList();
    overlayDirty_ = true;
}

namespace {

bool IsAncestorOrSelf(const ni::NiAVObject* ancestor, const ni::NiAVObject* object) {
    for (const ni::NiAVObject* p = object; p; p = p->parent)
        if (p == ancestor) return true;
    return false;
}

std::size_t ControllerKeyCount(const ni::NiTimeController* controller) {
    if (const auto* keyframe = dynamic_cast<const ni::NiKeyframeController*>(controller)) {
        const auto* data = keyframe->Data();
        if (!data) return 0;
        std::size_t count = data->positions.keys.size() + data->scales.keys.size();
        if (data->rotations.type == ni::KeyType::Euler) {
            for (const auto& euler : data->rotations.euler)
                for (const auto& axis : euler.axes) count += axis.keys.size();
        } else {
            count += data->rotations.keys.size();
        }
        return count;
    }
    if (const auto* vis = dynamic_cast<const ni::NiVisController*>(controller)) {
        const auto* data = dynamic_cast<const ni::NiVisData*>(vis->dataPtr.Get());
        return data ? data->keys.size() : 0;
    }
    if (const auto* uv = dynamic_cast<const ni::NiUVController*>(controller)) {
        const auto* data = dynamic_cast<const ni::NiUVData*>(uv->dataPtr.Get());
        if (!data) return 0;
        std::size_t count = 0;
        for (const auto& group : data->groups) count += group.keys.size();
        return count;
    }
    if (const auto* flip = dynamic_cast<const ni::NiFlipController*>(controller)) return flip->sources.size();
    if (const auto* morpher = dynamic_cast<const ni::NiGeomMorpherController*>(controller)) {
        const auto* data = dynamic_cast<const ni::NiMorphData*>(morpher->dataPtr.Get());
        return data ? data->morphs.size() : 0;
    }
    return 0;
}

bool IsSafePreviewController(const ni::NiTimeController* controller) {
    // Only these controllers mutate the cloned scene object's own transform/visibility. UV, alpha and
    // material-colour controllers can write through shared geometry/property data in NiClone and are
    // therefore inspection-only in the isolated preview.
    return dynamic_cast<const ni::NiKeyframeController*>(controller) ||
           dynamic_cast<const ni::NiVisController*>(controller);
}

bool IsPreviewableController(const ni::NiTimeController* controller) {
    return IsSafePreviewController(controller);
}

bool IsPreviewableSequence(const ni::NiSequence* sequence) {
    if (!sequence || sequence->ControllerCount() == 0) return false;
    for (u32 i = 0; i < sequence->ControllerCount(); ++i) {
        const ni::NiTimeController* controller = sequence->Controller(i);
        if (!IsSafePreviewController(controller)) return false;
    }
    return true;
}

// Do not use ni::StopAnimations/StartAnimations here: those helpers also traverse NiProperties, which NiClone
// intentionally shares with the live scene. Only touch controller chains owned by cloned NiAVObjects.
void StopPreviewControllers(ni::NiAVObject* root) {
    if (!root) return;
    std::unordered_set<const ni::NiAVObject*> visited;
    std::function<void(ni::NiAVObject*, unsigned)> visit = [&](ni::NiAVObject* object, unsigned depth) {
        if (!object || depth > 256 || !visited.insert(object).second) return;
        for (ni::NiTimeController* c = object->controller.Get(); c; c = c->nextControllerPtr.Get()) c->Stop();
        if (auto* node = dynamic_cast<ni::NiNode*>(object))
            for (const auto& child : node->Children()) if (child) visit(child.Get(), depth + 1);
    };
    visited.reserve(256);
    visit(root, 0);
}

void StartPreviewControllers(ni::NiAVObject* root) {
    if (!root) return;
    constexpr f32 kFirstPreviewTime = -3.4028234663852886e38f;
    std::unordered_set<const ni::NiAVObject*> visited;
    std::function<void(ni::NiAVObject*, unsigned)> visit = [&](ni::NiAVObject* object, unsigned depth) {
        if (!object || depth > 256 || !visited.insert(object).second) return;
        for (ni::NiTimeController* c = object->controller.Get(); c; c = c->nextControllerPtr.Get())
            if (IsSafePreviewController(c)) c->Start(kFirstPreviewTime);
        if (auto* node = dynamic_cast<ni::NiNode*>(object))
            for (const auto& child : node->Children()) if (child) visit(child.Get(), depth + 1);
    };
    visited.reserve(256);
    visit(root, 0);
}

void UpdatePreviewControllers(ni::NiAVObject* root, f32 time, ni::NiKeyframeManager* manager) {
    if (!root) return;
    std::unordered_set<const ni::NiAVObject*> visited;
    std::function<void(ni::NiAVObject*, unsigned)> visit = [&](ni::NiAVObject* object, unsigned depth) {
        if (!object || depth > 256 || !visited.insert(object).second) return;
        for (ni::NiTimeController* c = object->controller.Get(); c; c = c->nextControllerPtr.Get()) {
            if (c == manager || IsSafePreviewController(c)) c->Update(time);
        }
        if (auto* node = dynamic_cast<ni::NiNode*>(object))
            for (const auto& child : node->Children()) if (child) visit(child.Get(), depth + 1);
    };
    visited.reserve(256);
    visit(root, 0);
}

void SetControllerCycle(ni::NiAVObject* root, bool loop) {
    if (!root) return;
    const u16 cycle = loop ? 0u : 2u;
    std::unordered_set<const ni::NiAVObject*> visited;
    std::function<void(ni::NiAVObject*, unsigned)> visit = [&](ni::NiAVObject* object, unsigned depth) {
        if (!object || depth > 256 || !visited.insert(object).second) return;
        for (ni::NiTimeController* c = object->controller.Get(); c; c = c->nextControllerPtr.Get())
            if (IsSafePreviewController(c)) c->flags = static_cast<u16>((c->flags & 0xFFF9u) | (cycle << 1));
        if (auto* node = dynamic_cast<ni::NiNode*>(object))
            for (const auto& child : node->Children()) if (child) visit(child.Get(), depth + 1);
    };
    visited.reserve(256);
    visit(root, 0);
}

void SetSequencePreviewCycle(ni::NiSequence* sequence, bool loop) {
    if (!sequence) return;
    const u16 cycle = loop ? 0u : 2u;
    for (u32 i = 0; i < sequence->ControllerCount(); ++i) {
        if (ni::NiTimeController* controller = sequence->Controller(i))
            controller->flags = static_cast<u16>((controller->flags & 0xFFF9u) | (cycle << 1));
    }
}

// NiClone intentionally copies geometry/property references but does not copy the renderer's pushed-down
// property/effect states. A cloned object is detached from its original ancestors, so rebuilding properties on
// the preview root without restoring those ancestors would leave NiGeometry::propertyState at its default
// (untextured) state. Flatten the source ancestors' inherited state onto the isolated preview root, farthest
// ancestor first; the clone's own properties then retain their normal override priority.
// Effects are copied as non-owning references only. This does not attach the preview root to the live effects'
// affected-node lists or otherwise mutate the live scene.
void InheritPreviewRenderState(const ni::NiAVObject* source, ni::NiNode& previewRoot) {
    std::vector<const ni::NiAVObject*> ancestors;
    ancestors.reserve(32);
    for (const ni::NiAVObject* parent = source ? source->parent : nullptr;
         parent && ancestors.size() < 256; parent = parent->parent) {
        ancestors.push_back(parent);
    }
    std::reverse(ancestors.begin(), ancestors.end());

    for (const ni::NiAVObject* ancestor : ancestors) {
        for (const auto& property : ancestor->properties) {
            if (property) previewRoot.properties.emplace_back(property.Get());
        }
        if (const auto* node = dynamic_cast<const ni::NiNode*>(ancestor)) {
            for (const auto& effect : node->effects) {
                if (effect) previewRoot.effects.emplace_back(effect.Get());
            }
        }
    }
}

}  // namespace

void ViewerWindow::UpdateSelectedAnimations(const game::LevelData* level) {
    animationEntries_.clear();
    selectedAnimationEntry_ = 0;
    animationScroll_ = 0;
    animationEntriesDirty_ = false;
    if (!selectedObject_) { overlayDirty_ = true; return; }

    const ni::NiAVObject* selected = selectedObject_.Get();
    constexpr std::size_t kMaxEntries = 128;
    auto pushEntry = [&](AnimationEntry entry) {
        if (animationEntries_.size() < kMaxEntries) animationEntries_.push_back(std::move(entry));
    };

    // Match named LevelAnimation targets against the selected node and its parent/child ancestry.
    if (level && level->animations) {
        for (const auto& owned : level->animations->list) {
            const fut::level::LevelAnimation* animation = owned.get();
            if (!animation || !animation->target) continue;
            const ni::NiAVObject* target = animation->target.Get();
            if (!IsAncestorOrSelf(target, selected) && !IsAncestorOrSelf(selected, target)) continue;
            for (const auto& clip : animation->clips) {
                if (!clip) continue;
                AnimationEntry entry;
                entry.kind = AnimationEntry::Kind::LevelClip;
                entry.source = animation->target.Get();
                entry.sequence = clip->sequence.Get();
                entry.runtimeAnimation = animation;
                entry.label = animation->name + " / " + clip->name;
                entry.duration = std::max(clip->duration, 0.0f);
                const std::size_t tracks = clip->sequence ? clip->sequence->ControllerCount() : 0;
                std::size_t textKeys = 0;
                if (clip->sequence) {
                    if (const auto* keys = dynamic_cast<const ni::NiTextKeyExtraData*>(clip->sequence->textKeysObj.Get())) {
                        textKeys = keys->keys.size();
                        if (!keys->keys.empty()) {
                            entry.textKeySummary = "EVENTS: ";
                            const std::size_t shown = std::min<std::size_t>(keys->keys.size(), 3);
                            for (std::size_t i = 0; i < shown; ++i) {
                                if (i) entry.textKeySummary += " | ";
                                char keyTime[24];
                                std::snprintf(keyTime, sizeof keyTime, "%.2F:", keys->keys[i].time);
                                entry.textKeySummary += keyTime;
                                entry.textKeySummary += keys->keys[i].text;
                            }
                            if (keys->keys.size() > shown) entry.textKeySummary += " | ...";
                        }
                    }
                }
                char detail[128];
                std::snprintf(detail, sizeof detail, "LEVEL CLIP  %.2f SEC  %u TRACKS  %u TEXT KEYS",
                              clip->duration, unsigned(tracks), unsigned(textKeys));
                entry.details = detail;
                const bool safeSequence = IsPreviewableSequence(clip->sequence.Get());
                if (clip->sequence && !safeSequence) entry.details += "  (PROPERTY TRACKS: INSPECTION ONLY)";
                char runtime[128];
                std::snprintf(runtime, sizeof runtime, "%s  %s  %s%s  T=%.2F",
                              animation->autoPlay ? "AUTO" : "SCRIPT",
                              animation->playing ? "PLAYING" : "STOPPED",
                              animation->loop ? "LOOP" : "ONCE", animation->reverse ? " REV" : "",
                              animation->time);
                entry.runtimeState = runtime;
                entry.previewable = bool(entry.source) && bool(entry.sequence) && safeSequence && clip->duration >= 0.0f;
                pushEntry(std::move(entry));
            }
        }
    }

    std::unordered_set<const ni::NiAVObject*> visitedObjects;
    std::unordered_set<const ni::NiTimeController*> visitedControllers;
    std::unordered_set<const ni::NiFltAnimationNode*> visitedFlipbooks;
    std::size_t inspectedNodes = 0;
    constexpr std::size_t kMaxInspectedNodes = 12000;
    auto addObjectAnimations = [&](ni::NiAVObject* object) {
        if (!object) return;
        if (auto* flipbook = dynamic_cast<ni::NiFltAnimationNode*>(object)) {
            if (visitedFlipbooks.insert(flipbook).second) {
                AnimationEntry entry;
                entry.kind = AnimationEntry::Kind::Flipbook;
                entry.source = flipbook;
                entry.label = (flipbook->name.empty() ? std::string("NiFltAnimationNode") : flipbook->name) + " / FLIPBOOK";
                entry.duration = std::max(flipbook->period, 0.01f);
                char detail[128];
                std::snprintf(detail, sizeof detail, "FLIPBOOK  %u FRAMES  PERIOD %.3F SEC  %s",
                              unsigned(flipbook->ChildCount()), flipbook->period,
                              (flipbook->flags & ni::kNiFltPingPong) ? "PING-PONG" : "LOOP");
                entry.details = detail;
                entry.previewable = flipbook->ChildCount() > 0 && flipbook->period > 0.0f;
                pushEntry(std::move(entry));
            }
        }

        auto addControllerChain = [&](ni::NiObjectNET* objectNet) {
            if (!objectNet) return;
            for (ni::NiTimeController* controller = objectNet->controller.Get(); controller;
                 controller = controller->nextControllerPtr.Get()) {
                if (dynamic_cast<ni::NiKeyframeManager*>(controller)) continue;
                if (!visitedControllers.insert(controller).second) continue;
                const std::string_view type = controller->ClassName();
                if (type != ni::NiKeyframeController::kClassName && type != ni::NiVisController::kClassName &&
                    type != ni::NiUVController::kClassName && type != ni::NiFlipController::kClassName &&
                    type != ni::NiGeomMorpherController::kClassName && type != ni::NiAlphaController::kClassName &&
                    type != ni::NiMaterialColorController::kClassName) continue;
                AnimationEntry entry;
                entry.kind = AnimationEntry::Kind::Controller;
                entry.controller = controller;
                ni::NiAVObject* targetObject = dynamic_cast<ni::NiAVObject*>(controller->targetPtr);
                entry.source = targetObject ? targetObject : selectedObject_.Get();
                const std::string targetName = targetObject && !targetObject->name.empty() ? targetObject->name : "selected subtree";
                entry.label = targetName + " / " + std::string(type);
                const float spanRaw = std::abs(controller->hiKeyTime - controller->loKeyTime);
                const float frequencyRaw = std::abs(controller->frequency);
                const float span = std::isfinite(spanRaw) ? spanRaw : 0.0f;
                const float frequency = std::isfinite(frequencyRaw) ? frequencyRaw : 1.0f;
                entry.duration = span > 0.0f ? span / std::max(frequency, 0.001f) : 1.0f;
                if (!std::isfinite(entry.duration)) entry.duration = 1.0f;
                entry.duration = std::clamp(entry.duration, 0.01f, 3600.0f);
                char detail[160];
                std::snprintf(detail, sizeof detail, "%s  %s  RANGE %.2F..%.2F  FREQ %.2F  %u KEYS",
                              controller->IsActive() ? "ACTIVE" : "INACTIVE",
                              controller->CycleType() == 0 ? "LOOP" : controller->CycleType() == 1 ? "PING-PONG" : "CLAMP",
                              controller->loKeyTime, controller->hiKeyTime, controller->frequency,
                              unsigned(ControllerKeyCount(controller)));
                entry.details = detail;
                entry.previewable = IsPreviewableController(controller) && bool(entry.source);
                entry.runtimeState = entry.previewable ? "PREVIEW AVAILABLE" : "INSPECTION ONLY - SHARED PROPERTY / TEXTURE TRACK";
                pushEntry(std::move(entry));
            }
        };
        addControllerChain(object);
        for (const auto& property : object->properties) if (property) addControllerChain(property.Get());
    };

    // Include parent-owned controllers as they may be responsible for animating the selected child.
    for (ni::NiAVObject* parent = selectedObject_.Get(); parent && inspectedNodes < 32; parent = parent->parent) {
        addObjectAnimations(parent);
        ++inspectedNodes;
    }
    std::function<void(ni::NiAVObject*, unsigned)> walk = [&](ni::NiAVObject* object, unsigned depth) {
        if (!object || depth > 128 || inspectedNodes >= kMaxInspectedNodes || animationEntries_.size() >= kMaxEntries) return;
        if (!visitedObjects.insert(object).second) return;
        ++inspectedNodes;
        addObjectAnimations(object);
        if (auto* node = dynamic_cast<ni::NiNode*>(object))
            for (const auto& child : node->Children()) if (child) walk(child.Get(), depth + 1);
    };
    walk(selectedObject_.Get(), 0);
    overlayDirty_ = true;
}

void ViewerWindow::SelectAnimationEntry(std::size_t index) {
    selectedAnimationEntry_ = animationEntries_.empty() ? 0 : std::min(index, animationEntries_.size() - 1);
    overlayDirty_ = true;
}

void ViewerWindow::StopAnimationPreview() {
    if (animationPreviewManager_) {
        animationPreviewManager_->DeactivateAll();
        animationPreviewManager_->RemoveAllSequences();
        animationPreviewManager_->SetTarget(nullptr);
    }
    animationPreviewManager_ = nullptr;
    animationPreviewSequence_ = nullptr;
    animationPreviewFlipbook_ = nullptr;
    animationPreviewObject_ = nullptr;
    animationPreviewScene_ = nullptr;
    const bool wasActive = animationPreviewActive_;
    animationPreviewActive_ = false;
    animationPreviewPlaying_ = false;
    animationPreviewTime_ = 0.0f;
    animationPreviewDuration_ = 0.0f;
    animationPreviewLastUpdateNs_ = 0;
    if (wasActive && resources_ && resources_->camera) {
        cameraPosition_[0] = savedPreviewCameraPosition_[0];
        cameraPosition_[1] = savedPreviewCameraPosition_[1];
        cameraPosition_[2] = savedPreviewCameraPosition_[2];
        yaw_ = savedPreviewYaw_;
        pitch_ = savedPreviewPitch_;
        sceneScale_ = savedPreviewSceneScale_;
        moveSpeed_ = savedPreviewMoveSpeed_;
        paused_ = savedPreviewPaused_;
        UpdateCameraFrustum();
        UpdateCameraTransform();
    }
    animationPreviewStatus_ = "PREVIEW STOPPED";
    overlayDirty_ = true;
}

void ViewerWindow::StartAnimationPreview(std::size_t index) {
    if (index >= animationEntries_.size()) return;
    const AnimationEntry& entry = animationEntries_[index];
    if (!entry.previewable || !entry.source) {
        animationPreviewStatus_ = "CONTROLLER IS INSPECTION-ONLY";
        overlayDirty_ = true;
        return;
    }
    if (animationPreviewActive_) StopAnimationPreview();
    ClearMovementKeys();

    std::vector<std::string> unsupported;
    ni::NiPointer<ni::NiObject> clonedObject = ni::Clone(entry.source.Get(), &unsupported);
    ni::NiAVObject* clonedAv = dynamic_cast<ni::NiAVObject*>(clonedObject.Get());
    if (!clonedAv) {
        animationPreviewStatus_ = unsupported.empty() ? "OBJECT CLONE FAILED" : "CLONE UNSUPPORTED: " + unsupported.front();
        overlayDirty_ = true;
        return;
    }
    ni::NiPointer<ni::NiAVObject> clonedObjectRef(clonedAv);
    clonedAv->local = ni::NiTransform{}; // remove level placement but preserve internal model transforms
    StopPreviewControllers(clonedAv);

    ni::NiPointer<ni::NiSequence> clonedSequence;
    ni::NiPointer<ni::NiKeyframeManager> manager;
    ni::NiPointer<ni::NiFltAnimationNode> flipbook;
    if (entry.kind == AnimationEntry::Kind::LevelClip) {
        if (!entry.sequence) {
            animationPreviewStatus_ = "CLIP HAS NO LOADED SEQUENCE";
            overlayDirty_ = true;
            return;
        }
        if (!IsPreviewableSequence(entry.sequence.Get())) {
            animationPreviewStatus_ = "PROPERTY / TEXTURE TRACKS ARE INSPECTION-ONLY";
            overlayDirty_ = true;
            return;
        }
        clonedSequence = ni::CloneSequence(*entry.sequence.Get(), &unsupported);
        if (!clonedSequence) {
            animationPreviewStatus_ = "SEQUENCE CLONE FAILED";
            overlayDirty_ = true;
            return;
        }
        manager = new ni::NiKeyframeManager(clonedAv);
        if (!manager->AddSequence(clonedSequence.Get(), true)) {
            manager->SetTarget(nullptr);
            animationPreviewStatus_ = "COULD NOT LINK SEQUENCE TO CLONE";
            overlayDirty_ = true;
            return;
        }
        SetSequencePreviewCycle(clonedSequence.Get(), animationPreviewLoop_);
        clonedSequence->offset = 0.0f;
        if (!manager->ActivateSequence(clonedSequence.Get(), 0)) {
            manager->RemoveAllSequences();
            manager->SetTarget(nullptr);
            animationPreviewStatus_ = "COULD NOT ACTIVATE CLONED SEQUENCE";
            overlayDirty_ = true;
            return;
        }
    } else if (entry.kind == AnimationEntry::Kind::Flipbook) {
        flipbook = dynamic_cast<ni::NiFltAnimationNode*>(clonedAv);
        if (!flipbook || flipbook->ChildCount() == 0) {
            animationPreviewStatus_ = "FLIPBOOK CLONE HAS NO FRAMES";
            overlayDirty_ = true;
            return;
        }
        StartPreviewControllers(clonedAv);
        SetControllerCycle(clonedAv, animationPreviewLoop_);
    } else {
        StartPreviewControllers(clonedAv);
        SetControllerCycle(clonedAv, animationPreviewLoop_);
    }

    animationPreviewScene_ = new ni::NiNode;
    InheritPreviewRenderState(entry.source.Get(), *animationPreviewScene_);
    animationPreviewScene_->AttachChild(clonedAv, true);
    // Rebuild the renderer states for the isolated clone. In particular, NiTexturingProperty must be pushed to
    // each cloned geometry before the shared D3D11 renderer draws it; otherwise EnsureRenderData supplies the
    // default property state and the preview appears as an untextured/flat model.
    animationPreviewScene_->UpdateProperties();
    animationPreviewScene_->UpdateEffects();
    animationPreviewObject_ = clonedAv;
    animationPreviewManager_ = manager.Get();
    animationPreviewSequence_ = clonedSequence.Get();
    animationPreviewFlipbook_ = flipbook.Get();
    animationPreviewDuration_ = std::isfinite(entry.duration)
        ? std::clamp(entry.duration, 0.01f, 3600.0f) : 1.0f;
    animationPreviewTime_ = 0.0f;
    savedPreviewPaused_ = paused_;
    paused_ = false;
    animationPreviewPlaying_ = true;
    animationPreviewActive_ = true;
    animationPreviewLastUpdateNs_ = SDL_GetTicksNS();
    animationPreviewStatus_ = "ISOLATED CLONE - TRANSFORM/VIS ONLY; TEXT KEYS SUPPRESSED";

    savedPreviewCameraPosition_[0] = cameraPosition_[0];
    savedPreviewCameraPosition_[1] = cameraPosition_[1];
    savedPreviewCameraPosition_[2] = cameraPosition_[2];
    savedPreviewYaw_ = yaw_;
    savedPreviewPitch_ = pitch_;
    savedPreviewSceneScale_ = sceneScale_;
    savedPreviewMoveSpeed_ = moveSpeed_;

    // NiSwitchNode may update only the currently selected child. Choose the first flipbook frame
    // before the downward pass so its transforms and bounds are current when we frame the preview.
    if (animationPreviewFlipbook_) animationPreviewFlipbook_->index = 0;
    UpdatePreviewControllers(animationPreviewObject_.Get(), 0.0f, animationPreviewManager_.Get());
    animationPreviewScene_->UpdateDownwardPass(0.0f, false);
    animationPreviewScene_->UpdateWorldBound();
    FrameScene(animationPreviewScene_.Get());
    animationPreviewScene_->UpdateDownwardPass(0.0f, false);
    animationPreviewScene_->UpdateWorldBound();
    if (resources_ && resources_->camera) UpdateCameraTransform();
    overlaySceneData_.reset();
    UpdateTitle();
    overlayDirty_ = true;
}

void ViewerWindow::UpdateAnimationPreview() {
    if (!animationPreviewActive_ || !animationPreviewScene_) return;
    const Uint64 now = SDL_GetTicksNS();
    float dt = 0.0f;
    if (animationPreviewLastUpdateNs_ && now >= animationPreviewLastUpdateNs_)
        dt = std::clamp(float(double(now - animationPreviewLastUpdateNs_) / 1.0e9), 0.0f, 0.1f);
    animationPreviewLastUpdateNs_ = now;

    if (animationPreviewPlaying_) {
        animationPreviewTime_ += dt * animationPreviewSpeed_;
        if (animationPreviewLoop_ && animationPreviewDuration_ > 0.0f) {
            animationPreviewTime_ = std::fmod(animationPreviewTime_, animationPreviewDuration_);
        } else if (animationPreviewTime_ >= animationPreviewDuration_) {
            animationPreviewTime_ = animationPreviewDuration_;
            animationPreviewPlaying_ = false;
        }
    }

    // Cycle flags are applied when preview starts or when the user toggles loop mode; avoid recursively
    // walking the cloned scene on every frame. Advance only the cloned object tree. The live LevelAnimation and script text-key dispatcher are never called.
    // Select the flipbook frame before UpdateDownwardPass: NiSwitchNode can update only the active child,
    // so doing this afterwards would leave that frame's world transform one tick behind.
    if (animationPreviewFlipbook_) {
        const u32 frameCount = animationPreviewFlipbook_->ChildCount();
        const float period = animationPreviewFlipbook_->period;
        if (frameCount && period > 0.0f) {
            double x = animationPreviewLoop_
                ? std::fmod(double(animationPreviewTime_), double(period))
                : std::clamp(double(animationPreviewTime_), 0.0, double(period));
            if (x < 0.0) x += period;
            double frame;
            if (animationPreviewFlipbook_->flags & ni::kNiFltPingPong) {
                if (x > double(period) * 0.5) x = double(period) - x;
                frame = (double(frameCount) / period) * x * 2.0;
            } else {
                frame = (double(frameCount) / period) * x;
            }
            animationPreviewFlipbook_->index = std::clamp<s32>(static_cast<s32>(frame), 0,
                                                               static_cast<s32>(frameCount) - 1);
        }
    }
    UpdatePreviewControllers(animationPreviewObject_.Get(), animationPreviewTime_, animationPreviewManager_.Get());
    // updateControllers=false is essential here: NiAVObject::UpdateControllers(true) also advances controllers
    // attached to shared NiProperties. The cloned object's safe controller chains were updated explicitly above.
    animationPreviewScene_->UpdateDownwardPass(animationPreviewTime_, false);
    animationPreviewScene_->UpdateWorldBound();
}

void ViewerWindow::ClearSelection() {
    const bool hadSelection = bool(selectedObject_) || bool(selectedScriptDebugInfo_) ||
                              !scriptReferences_.empty() || scriptPanelOpen_;
    SetSelectedObject(nullptr);
    selectionNeedsScriptUpdate_ = false;
    selectedScriptDebugInfo_.reset();
    scriptReferences_.clear();
    scriptReferenceScroll_ = 0;
    scriptCodeLines_.clear();
    scriptNavigationLine_ = static_cast<std::size_t>(-1);
    scriptVisibleFunctions_.clear();
    scriptFunctionCodeCache_.clear();
    scriptCodeLinks_.clear();
    selectedScriptFunction_ = static_cast<std::size_t>(-1);
    scriptCodeScroll_ = scriptFunctionScroll_ = 0;
    scriptPanelOpen_ = false;
    if (hadSelection) overlayDirty_ = true;
}

void ViewerWindow::RebuildSceneHierarchy(ni::NiAVObject* scene) {
    hierarchyEntries_.clear();
    hierarchyVisibleIndices_.clear();
    hierarchyExpanded_.clear();
    hierarchyScroll_ = 0;
    hierarchyMatchCount_ = 0;
    hierarchyTruncated_ = false;
    hierarchyRowsDirty_ = true;
    hierarchyRefreshPending_ = false;
    if (!scene) {
        overlayDirty_ = true;
        return;
    }

    std::unordered_set<const ni::NiAVObject*> visited;
    visited.reserve(8192);
    std::function<void(ni::NiAVObject*, std::size_t, unsigned)> append =
        [&](ni::NiAVObject* object, std::size_t parentIndex, unsigned depth) {
            if (!object) return;
            if (depth > 128 || hierarchyEntries_.size() >= kMaxHierarchyNodes) {
                hierarchyTruncated_ = true;
                return;
            }
            if (!visited.insert(object).second) return;

            const std::size_t index = hierarchyEntries_.size();
            HierarchyEntry entry;
            entry.object = object;
            entry.parentIndex = parentIndex;
            entry.depth = u16(std::min(depth, 65535u));
            const std::string className(object->ClassName());
            entry.displayText = object->name.empty() ? className : object->name + " <" + className + ">";
            if (object->flags & ni::kNiAVHidden) entry.displayText = "(H) " + entry.displayText;
            entry.searchText = LowerAscii(object->name + " " + className);
            hierarchyEntries_.push_back(std::move(entry));

            if (auto* node = dynamic_cast<ni::NiNode*>(object)) {
                const auto& children = node->Children();
                u32 validChildren = 0;
                for (const auto& child : children) if (child) ++validChildren;
                hierarchyEntries_[index].childCount = validChildren;
                for (const auto& child : children) {
                    if (!child) continue;
                    if (hierarchyEntries_.size() >= kMaxHierarchyNodes) {
                        hierarchyTruncated_ = true;
                        break;
                    }
                    append(child.Get(), index, depth + 1);
                }
                // Default to showing the root and its immediate children, but keep deeper branches collapsed.
                if (depth <= 1) hierarchyExpanded_.insert(object);
            }
            hierarchyEntries_[index].subtreeEnd = hierarchyEntries_.size();
        };
    append(scene, static_cast<std::size_t>(-1), 0);
    overlayDirty_ = true;
}

void ViewerWindow::UpdateSelectedScriptReferences(const game::LevelData* level) {
    selectedScriptDebugInfo_ = level ? level->scriptDebugInfo : nullptr;
    scriptReferences_.clear();
    scriptReferenceScroll_ = 0;
    if (!selectedObject_ || !selectedScriptDebugInfo_ || !selectedScriptDebugInfo_->IsLoaded()) {
        RebuildScriptFunctionList();
        overlayDirty_ = true;
        return;
    }

    std::vector<std::string> names;
    auto addName = [&](const std::string& value) {
        if (value.empty() || names.size() >= 256) return;
        names.push_back(value);
        // UDS marker names conventionally encode a type and a script-facing label, e.g. Box::CheckpointA.
        // The web viewer searches both the full node name and the part after the first colon separator.
        std::size_t split = value.find("::");
        std::size_t skip = 2;
        if (split == std::string::npos) { split = value.find(':'); skip = 1; }
        if (split != std::string::npos && split + skip < value.size()) names.push_back(value.substr(split + skip));
        // Entity marker names may be Class|instance::label. Preserve the name and also search the class token.
        const std::size_t bar = value.find('|');
        if (bar != std::string::npos && bar > 0) names.push_back(value.substr(0, bar));
    };

    // Search the selected node and its ancestor chain, matching the browser viewer's shape/marker ancestry lookup.
    const ni::NiAVObject* object = selectedObject_.Get();
    for (int depth = 0; object && depth < 12; ++depth, object = object->parent) {
        addName(object->name);
        const ni::NiExtraData* extra = object->extraData.Get();
        for (int count = 0; extra && count < 32; ++count, extra = extra->nextData.Get()) {
            if (const auto* stringData = dynamic_cast<const ni::NiStringExtraData*>(extra))
                addName(stringData->string);
        }
    }

    scriptReferences_ = selectedScriptDebugInfo_->FindReferences(names);
    RebuildScriptFunctionList();
    overlayDirty_ = true;
}

const std::string& ViewerWindow::ScriptFunctionCode(u32 functionIndex) {
    static const std::string empty;
    if (!selectedScriptDebugInfo_ || !selectedScriptDebugInfo_->IsLoaded() ||
        functionIndex >= selectedScriptDebugInfo_->Functions().size()) return empty;
    const auto found = scriptFunctionCodeCache_.find(functionIndex);
    if (found != scriptFunctionCodeCache_.end()) return found->second;
    std::vector<u32> lineOffsets;
    std::string code = selectedScriptDebugInfo_->Decompile(functionIndex, &lineOffsets);
    scriptFunctionLineOffsetCache_[functionIndex] = std::move(lineOffsets);
    return scriptFunctionCodeCache_.emplace(functionIndex, std::move(code)).first->second;
}

void ViewerWindow::SelectScriptFunction(u32 functionIndex) {
    if (!selectedScriptDebugInfo_ || !selectedScriptDebugInfo_->IsLoaded() ||
        functionIndex >= selectedScriptDebugInfo_->Functions().size()) {
        selectedScriptFunction_ = static_cast<std::size_t>(-1);
        scriptCodeLines_.clear();
        scriptCodeLineOffsets_.clear();
        scriptCodeLinks_.clear();
        scriptCodeScroll_ = 0;
        scriptNavigationLine_ = static_cast<std::size_t>(-1);
        scriptVariableRows_.clear();
        scriptVariableDisplayRows_.clear();
        scriptVariableScroll_ = 0;
        overlayDirty_ = true;
        return;
    }
    if (selectedScriptFunction_ == functionIndex && !scriptCodeLines_.empty()) return;

    selectedScriptFunction_ = functionIndex;
    scriptCodeScroll_ = 0;
    scriptNavigationLine_ = static_cast<std::size_t>(-1);
    scriptVariableScroll_ = 0;
    scriptCodeLines_.clear();
    scriptCodeLineOffsets_.clear();
    const std::string& code = ScriptFunctionCode(functionIndex);
    const auto lineOffsets = scriptFunctionLineOffsetCache_.find(functionIndex);
    if (lineOffsets != scriptFunctionLineOffsetCache_.end()) scriptCodeLineOffsets_ = lineOffsets->second;
    std::istringstream input(code);
    std::string line;
    while (std::getline(input, line) && scriptCodeLines_.size() < 12000)
        scriptCodeLines_.push_back(std::move(line));
    BuildScriptCodeLinks();
    overlayDirty_ = true;
}

void ViewerWindow::SelectScriptReference(std::size_t referenceIndex) {
    if (referenceIndex >= scriptReferences_.size() || !selectedScriptDebugInfo_ ||
        !selectedScriptDebugInfo_->IsLoaded()) return;

    const u32 functionIndex = scriptReferences_[referenceIndex].functionIndex;
    if (scriptSearchFocused_) SDL_StopTextInput(window_);
    scriptSearchFocused_ = false;
    // A reference click must always reveal the target function, even when a previous search hid it.
    if (!scriptSearch_.empty()) {
        scriptSearch_.clear();
        scriptFunctionScroll_ = 0;
        RebuildScriptFunctionList();
    }

    scriptPanelOpen_ = true;
    SelectScriptFunction(functionIndex);

    const auto selected = std::find(scriptVisibleFunctions_.begin(), scriptVisibleFunctions_.end(), functionIndex);
    if (selected != scriptVisibleFunctions_.end() && window_) {
        int width = 0, height = 0;
        SDL_GetWindowSize(window_, &width, &height);
        const std::size_t visibleRows = ScriptFunctionVisibleRows(height);
        const std::size_t selectedRow = std::size_t(std::distance(scriptVisibleFunctions_.begin(), selected));
        if (selectedRow < scriptFunctionScroll_) scriptFunctionScroll_ = selectedRow;
        else if (selectedRow >= scriptFunctionScroll_ + visibleRows)
            scriptFunctionScroll_ = selectedRow - visibleRows + 1;
    }
    overlayDirty_ = true;
}

void ViewerWindow::UpdateScriptRuntimeDebug() {
    if (!scriptProgram_ || !selectedScriptDebugInfo_ || !selectedScriptDebugInfo_->IsLoaded()) {
        scriptVariableRows_.clear();
        return;
    }

    const script::ScriptTracepointHit hit = script::LatestTracepointHit();
    if (!hit.program && lastExecutedScriptFunction_ != ~u32(0)) {
        // ProgramUnload clears the VM's latest-hit record. Do not leave a stale green line behind after a level reload.
        lastExecutedScriptFunction_ = ~u32(0);
        lastExecutedScriptOffset_ = ~u32(0);
        if (scriptPanelOpen_) overlayDirty_ = true;
    }
    if (hit.program == scriptProgram_ && hit.sequence > scriptTracepointSequence_) {
        scriptTracepointSequence_ = hit.sequence;
        lastExecutedScriptOffset_ = hit.bytecodeOffset;
        u32 hitFunction = ~u32(0);
        if (selectedScriptDebugInfo_->FindFunctionForBytecodeOffset(hit.bytecodeOffset, hitFunction)) {
            lastExecutedScriptFunction_ = hitFunction;
            // Follow hits while the pseudocode viewer is open. If the user closes it, keep collecting the last hit
            // without repeatedly forcing the panel back open; reopening the panel jumps to that saved hit.
            if (scriptPanelOpen_) FocusLastScriptTracepoint();
        }
    }

    scriptVariableRows_.clear();
    if (selectedScriptFunction_ >= selectedScriptDebugInfo_->Functions().size()) return;
    const auto variables = selectedScriptDebugInfo_->Variables(u32(selectedScriptFunction_));
    if (variables.empty()) {
        scriptVariableRows_.push_back({"NO DEBUG VARIABLES", false, {}});
        return;
    }

    const auto liveFrames = script::GetLiveFrames(scriptProgram_);
    std::size_t matchingFrames = 0;
    for (const auto& frame : liveFrames) {
        u32 functionIndex = ~u32(0);
        if (!selectedScriptDebugInfo_->FindFunctionForBytecodeOffset(frame.pcOffset, functionIndex) ||
            functionIndex != selectedScriptFunction_) continue;

        ++matchingFrames;
        char header[96];
        if (frame.current)
            std::snprintf(header, sizeof(header), "THREAD %u  ACTIVE", frame.threadTag);
        else
            std::snprintf(header, sizeof(header), "THREAD %u  CALLER %u", frame.threadTag, frame.depth + 1);
        scriptVariableRows_.push_back({header, true, {}});

        for (const auto& variable : variables) {
            if (scriptVariableRows_.size() >= 256) break;
            const script::VmAddr address = frame.frame + variable.offset;
            u32 rawValue = 0;
            const std::string value = script::ReadVmU32(address, rawValue)
                ? FormatScriptVariableValue(variable, rawValue, address) : "<unavailable>";
            const std::string type = variable.typeName.empty() ? "word" : variable.typeName;
            const std::string argument = variable.argument ? "arg" : "local";
            scriptVariableRows_.push_back({argument + " " + variable.name + " : " + type, false, value});
        }
        if (scriptVariableRows_.size() >= 256) break;
    }

    if (!matchingFrames) scriptVariableRows_.push_back({"FUNCTION NOT CURRENTLY ACTIVE", false, {}});
}

void ViewerWindow::FocusLastScriptTracepoint() {
    if (!selectedScriptDebugInfo_ || !selectedScriptDebugInfo_->IsLoaded() ||
        lastExecutedScriptFunction_ >= selectedScriptDebugInfo_->Functions().size()) return;

    if (scriptSearchFocused_) SDL_StopTextInput(window_);
    scriptSearchFocused_ = false;
    if (!scriptSearch_.empty()) {
        scriptSearch_.clear();
        scriptFunctionScroll_ = 0;
        RebuildScriptFunctionList();
    }
    SelectScriptFunction(lastExecutedScriptFunction_);

    const auto functionIt = std::find(scriptVisibleFunctions_.begin(), scriptVisibleFunctions_.end(),
                                      lastExecutedScriptFunction_);
    if (functionIt != scriptVisibleFunctions_.end() && window_) {
        int width = 0, height = 0;
        SDL_GetWindowSize(window_, &width, &height);
        const std::size_t visibleRows = ScriptFunctionVisibleRows(height);
        const std::size_t row = std::size_t(std::distance(scriptVisibleFunctions_.begin(), functionIt));
        if (row < scriptFunctionScroll_) scriptFunctionScroll_ = row;
        else if (row >= scriptFunctionScroll_ + visibleRows)
            scriptFunctionScroll_ = row - visibleRows + 1;
    }

    std::size_t targetLine = scriptCodeLineOffsets_.size();
    for (std::size_t i = 0; i < scriptCodeLineOffsets_.size(); ++i)
        if (scriptCodeLineOffsets_[i] == lastExecutedScriptOffset_) targetLine = i;
    if (targetLine < scriptCodeLineOffsets_.size() && window_) {
        const std::size_t visibleRows = ScriptCodeVisibleRows(window_);
        if (targetLine < scriptCodeScroll_) scriptCodeScroll_ = targetLine;
        else if (targetLine >= scriptCodeScroll_ + visibleRows)
            scriptCodeScroll_ = targetLine - visibleRows + 1;
    }
    overlayDirty_ = true;
}

bool ViewerWindow::HandleScriptPanelRightClick(float x, float y) {
    if (!scriptPanelOpen_ || !window_) return false;
    int logicalWidth = 0, logicalHeight = 0;
    SDL_GetWindowSize(window_, &logicalWidth, &logicalHeight);
    if (logicalWidth <= 0 || logicalHeight <= 0) return false;

    const float panelH = ScriptPanelLogicalHeight(logicalHeight);
    const float panelY = float(logicalHeight) - panelH - 12.0f;
    const float panelX = 12.0f;
    const float panelW = std::max(300.0f, float(logicalWidth) - 456.0f);
    if (x < panelX || x >= panelX + panelW || y < panelY || y >= panelY + panelH) return false;

    const float listX = panelX + 8.0f;
    const float listW = std::min(190.0f, panelW * 0.34f);
    const float searchY = panelY + kScriptPanelHeaderHeight + kScriptPanelTopPadding;
    const float rowsY = searchY + kScriptSearchHeight + kScriptSearchToColumnsGap + kScriptColumnHeaderHeight;
    const float pagerY = panelY + panelH - kScriptPanelBottomPadding;
    const float codeX = listX + listW + 12.0f;
    const bool showVariables = panelW >= 650.0f;
    const float variablesW = showVariables
        ? ScriptVariableInspectorWidth(panelW, listW, scriptVariablePanelWidth_) : 0.0f;
    const float codeRight = showVariables ? panelX + panelW - variablesW - 18.0f : panelX + panelW - 8.0f;
    if (x < codeX || x >= codeRight || y < rowsY || y >= pagerY) return true;

    const std::size_t row = std::size_t((y - rowsY) / kScriptCodeLinePitch);
    const std::size_t lineIndex = scriptCodeScroll_ + row;
    if (!scriptProgram_ || !selectedScriptDebugInfo_ || !selectedScriptDebugInfo_->IsLoaded() ||
        selectedScriptFunction_ >= selectedScriptDebugInfo_->Functions().size() ||
        lineIndex >= scriptCodeLines_.size() || lineIndex >= scriptCodeLineOffsets_.size()) return true;

    const u32 bytecodeOffset = scriptCodeLineOffsets_[lineIndex];
    if (bytecodeOffset == ~u32(0)) return true;

    const bool enabled = !script::IsTracepointSet(scriptProgram_, bytecodeOffset);
    const auto& function = selectedScriptDebugInfo_->Functions()[selectedScriptFunction_];
    const std::string label = function.displayName + " :: " + ShortText(scriptCodeLines_[lineIndex], 100);
    script::SetTracepoint(scriptProgram_, bytecodeOffset, enabled, label);
    overlayDirty_ = true;
    return true;
}

void ViewerWindow::RebuildScriptFunctionList() {
    scriptVisibleFunctions_.clear();
    if (!selectedScriptDebugInfo_ || !selectedScriptDebugInfo_->IsLoaded()) {
        selectedScriptFunction_ = static_cast<std::size_t>(-1);
        scriptCodeLines_.clear();
        scriptCodeLineOffsets_.clear();
        scriptCodeLinks_.clear();
        scriptCodeScroll_ = scriptFunctionScroll_ = 0;
        scriptVariableRows_.clear();
        return;
    }

    const auto& functions = selectedScriptDebugInfo_->Functions();
    std::string query = LowerAscii(scriptSearch_);
    const std::size_t firstQueryChar = query.find_first_not_of(" \t\r\n");
    if (firstQueryChar == std::string::npos) query.clear();
    else query = query.substr(firstQueryChar, query.find_last_not_of(" \t\r\n") - firstQueryChar + 1);
    for (const auto& function : functions) {
        bool matches = query.empty() || LowerAscii(function.displayName).find(query) != std::string::npos;
        if (!matches && scriptSearchInCode_ && !query.empty())
            matches = LowerAscii(ScriptFunctionCode(function.index)).find(query) != std::string::npos;
        if (matches) scriptVisibleFunctions_.push_back(function.index);
    }

    const bool selectedVisible = std::find(scriptVisibleFunctions_.begin(), scriptVisibleFunctions_.end(),
                                           u32(selectedScriptFunction_)) != scriptVisibleFunctions_.end();
    if (scriptVisibleFunctions_.empty()) {
        SelectScriptFunction(std::numeric_limits<u32>::max());
        scriptFunctionScroll_ = 0;
        return;
    }
    if (!selectedVisible) SelectScriptFunction(scriptVisibleFunctions_.front());

    if (window_) {
        int width = 0, height = 0;
        SDL_GetWindowSize(window_, &width, &height);
        const std::size_t visibleRows = ScriptFunctionVisibleRows(height);
        const std::size_t maxScroll = scriptVisibleFunctions_.size() > visibleRows
            ? scriptVisibleFunctions_.size() - visibleRows : 0;
        scriptFunctionScroll_ = std::min(scriptFunctionScroll_, maxScroll);
        const auto selected = std::find(scriptVisibleFunctions_.begin(), scriptVisibleFunctions_.end(),
                                        u32(selectedScriptFunction_));
        if (selected != scriptVisibleFunctions_.end()) {
            const std::size_t selectedRow = std::size_t(std::distance(scriptVisibleFunctions_.begin(), selected));
            if (selectedRow < scriptFunctionScroll_) scriptFunctionScroll_ = selectedRow;
            else if (selectedRow >= scriptFunctionScroll_ + visibleRows)
                scriptFunctionScroll_ = selectedRow - visibleRows + 1;
        }
    }
}

void ViewerWindow::RebuildScriptSceneLookup(ni::NiAVObject* scene) {
    scriptSceneObjectLookup_.clear();
    scriptSceneLookupScene_ = scene;
    if (!scene) {
        scriptCodeLinks_.clear();
        return;
    }
    if (hierarchyEntries_.empty()) RebuildSceneHierarchy(scene);

    std::unordered_set<std::string> ambiguousAliases;
    auto addAlias = [&](std::string_view alias, ni::NiAVObject* object) {
        if (alias.empty() || !object) return;
        std::string key = LowerAscii(alias);
        if (ambiguousAliases.contains(key)) return;
        const auto [found, inserted] = scriptSceneObjectLookup_.try_emplace(key, object);
        if (!inserted && found->second != object) {
            scriptSceneObjectLookup_.erase(found);
            ambiguousAliases.insert(std::move(key));
        }
    };
    auto addName = [&](std::string_view name, ni::NiAVObject* object) {
        if (name.empty() || !object) return;
        addAlias(name, object);

        std::size_t split = name.find("::");
        std::size_t skip = 2;
        if (split == std::string_view::npos) { split = name.find(':'); skip = 1; }
        if (split != std::string_view::npos && split + skip < name.size())
            addAlias(name.substr(split + skip), object);

        const std::size_t bar = name.find('|');
        if (bar != std::string_view::npos && bar + 1 < name.size()) {
            const std::string_view instanceAndLabel = name.substr(bar + 1);
            addAlias(instanceAndLabel, object);
            const std::size_t separator = instanceAndLabel.find("::");
            if (separator != std::string_view::npos && separator > 0)
                addAlias(instanceAndLabel.substr(0, separator), object);
        }
    };

    for (const auto& entry : hierarchyEntries_) {
        ni::NiAVObject* object = entry.object.Get();
        if (!object) continue;
        addName(object->name, object);
        const ni::NiExtraData* extra = object->extraData.Get();
        for (int count = 0; extra && count < 32; ++count, extra = extra->nextData.Get()) {
            if (const auto* stringData = dynamic_cast<const ni::NiStringExtraData*>(extra))
                addName(stringData->string, object);
        }
    }
    BuildScriptCodeLinks();
}

void ViewerWindow::BuildScriptCodeLinks() {
    scriptCodeLinks_.clear();

    // First index the labels emitted by ScriptDebugInfo::Decompile (for example, "L1234:").
    // GOTO links are useful even before a scene is loaded, so they must not depend on object lookup.
    std::unordered_map<std::string, std::size_t> labelLines;
    for (std::size_t lineIndex = 0; lineIndex < scriptCodeLines_.size(); ++lineIndex) {
        const std::string& line = scriptCodeLines_[lineIndex];
        std::size_t start = 0;
        while (start < line.size() && std::isspace(static_cast<unsigned char>(line[start]))) ++start;
        if (line.size() - start < 3 || line[start] != 'L') continue;
        std::size_t end = start + 1;
        while (end < line.size() && std::isdigit(static_cast<unsigned char>(line[end]))) ++end;
        if (end > start + 1 && end < line.size() && line[end] == ':')
            labelLines.emplace(line.substr(start, end - start), lineIndex);
    }

    // Link the target token, not the whole GOTO statement, so clicks are precise and visibly underlined.
    for (std::size_t lineIndex = 0; lineIndex < scriptCodeLines_.size(); ++lineIndex) {
        const std::string& line = scriptCodeLines_[lineIndex];
        std::size_t cursor = 0;
        bool inString = false;
        while (cursor < line.size()) {
            if (inString) {
                if (line[cursor] == '\\') {
                    cursor += std::min<std::size_t>(2, line.size() - cursor);
                    continue;
                }
                if (line[cursor] == '"') inString = false;
                ++cursor;
                continue;
            }
            if (line[cursor] == '"') {
                inString = true;
                ++cursor;
                continue;
            }
            if (line.compare(cursor, 5, "goto ") == 0) {
                const std::size_t labelStart = cursor + 5;
                if (labelStart < line.size() && line[labelStart] == 'L') {
                    std::size_t labelEnd = labelStart + 1;
                    while (labelEnd < line.size() && std::isdigit(static_cast<unsigned char>(line[labelEnd]))) ++labelEnd;
                    if (labelEnd > labelStart + 1) {
                        const std::string label = line.substr(labelStart, labelEnd - labelStart);
                        const auto target = labelLines.find(label);
                        if (target != labelLines.end()) {
                            scriptCodeLinks_.push_back({lineIndex, labelStart, labelEnd, nullptr,
                                ScriptCodeLink::Kind::GotoLabel, target->second});
                        }
                    }
                    cursor = std::max(labelEnd, labelStart + 1);
                } else {
                    cursor += 5;
                }
                continue;
            }
            ++cursor;
        }
    }

    // Scene-name references retain their existing click-to-select behavior.
    if (!scriptSceneObjectLookup_.empty() && scriptSceneLookupScene_ == lastScene_) {
        for (std::size_t lineIndex = 0; lineIndex < scriptCodeLines_.size(); ++lineIndex) {
            const std::string& line = scriptCodeLines_[lineIndex];
            std::size_t cursor = 0;
            while ((cursor = line.find('"', cursor)) != std::string::npos) {
                const std::size_t start = cursor;
                std::size_t end = start + 1;
                while (end < line.size()) {
                    if (line[end] == '\\') { end += std::min<std::size_t>(2, line.size() - end); continue; }
                    if (line[end] == '"') break;
                    ++end;
                }
                if (end >= line.size()) break;
                const std::string value = DecodeScriptStringLiteral(std::string_view(line).substr(start + 1, end - start - 1));
                const auto object = scriptSceneObjectLookup_.find(LowerAscii(value));
                if (object != scriptSceneObjectLookup_.end() && object->second)
                    scriptCodeLinks_.push_back({lineIndex, start, end + 1, object->second,
                        ScriptCodeLink::Kind::SceneObject, static_cast<std::size_t>(-1)});
                cursor = end + 1;
            }
        }
    }

    std::stable_sort(scriptCodeLinks_.begin(), scriptCodeLinks_.end(),
        [](const ScriptCodeLink& a, const ScriptCodeLink& b) {
            if (a.lineIndex != b.lineIndex) return a.lineIndex < b.lineIndex;
            return a.startChar < b.startChar;
        });
}

bool ViewerWindow::BeginScriptVariableSplitterDrag(float x, float y) {
    if (!scriptPanelOpen_ || !window_) return false;

    int logicalWidth = 0, logicalHeight = 0;
    SDL_GetWindowSize(window_, &logicalWidth, &logicalHeight);
    if (logicalWidth <= 0 || logicalHeight <= 0) return false;

    const float panelH = ScriptPanelLogicalHeight(logicalHeight);
    const float panelY = float(logicalHeight) - panelH - 12.0f;
    const float panelX = 12.0f;
    const float panelW = std::max(300.0f, float(logicalWidth) - 456.0f);
    if (panelW < 650.0f) return false;

    const float searchY = panelY + kScriptPanelHeaderHeight + kScriptPanelTopPadding;
    const float columnsY = searchY + kScriptSearchHeight + kScriptSearchToColumnsGap;
    const float pagerY = panelY + panelH - kScriptPanelBottomPadding;
    if (y < columnsY || y >= pagerY) return false;

    const float listW = std::min(190.0f, panelW * 0.34f);
    const float variablesW = ScriptVariableInspectorWidth(panelW, listW, scriptVariablePanelWidth_);
    const float variablesX = panelX + panelW - variablesW - 8.0f;
    const float splitterX = variablesX - 6.0f;
    // A generous logical-pixel target makes the divider easy to grab at half-resolution overlay scale.
    if (x < splitterX - 12.0f || x > splitterX + 12.0f) return false;

    scriptVariableSplitterDragging_ = true;
    SDL_CaptureMouse(true);
    ClearMovementKeys();
    overlayDirty_ = true;
    return true;
}

bool ViewerWindow::HandleScriptPanelClick(float x, float y) {
    if (!scriptPanelOpen_ || !window_) return false;
    int logicalWidth = 0, logicalHeight = 0;
    SDL_GetWindowSize(window_, &logicalWidth, &logicalHeight);
    if (logicalWidth <= 0 || logicalHeight <= 0) return false;

    const float panelH = ScriptPanelLogicalHeight(logicalHeight);
    const float panelY = float(logicalHeight) - panelH - 12.0f;
    const float panelX = 12.0f;
    const float panelW = std::max(300.0f, float(logicalWidth) - 456.0f);
    const float searchX = panelX + 8.0f;
    const float searchY = panelY + kScriptPanelHeaderHeight + kScriptPanelTopPadding;
    const float searchW = std::max(120.0f, std::min(320.0f, panelW - 140.0f));
    const bool inSearch = x >= searchX && x < searchX + searchW && y >= searchY && y < searchY + kScriptSearchHeight;
    if (scriptSearchFocused_ && !inSearch) {
        SDL_StopTextInput(window_);
        scriptSearchFocused_ = false;
    }

    if (x < panelX || x >= panelX + panelW || y < panelY || y >= panelY + panelH) return false;

    // The entire panel consumes pointer clicks so they never accidentally select world geometry behind it.
    if (y < panelY + kScriptPanelHeaderHeight && x >= panelX + panelW - 30.0f) {
        scriptPanelOpen_ = false;
        if (scriptSearchFocused_) SDL_StopTextInput(window_);
        scriptSearchFocused_ = false;
        overlayDirty_ = true;
        return true;
    }

    if (inSearch) {
        if (x >= searchX + searchW - 20.0f) {
            scriptSearch_.clear();
            scriptFunctionScroll_ = 0;
            RebuildScriptFunctionList();
        } else {
            if (hierarchySearchFocused_) {
                SDL_StopTextInput(window_);
                hierarchySearchFocused_ = false;
            }
            if (!scriptSearchFocused_) SDL_StartTextInput(window_);
            scriptSearchFocused_ = true;
            ClearMovementKeys();
        }
        overlayDirty_ = true;
        return true;
    }

    const float toggleX = searchX + searchW + 10.0f;
    if (y >= searchY && y < searchY + kScriptSearchHeight && x >= toggleX && x < toggleX + 112.0f) {
        scriptSearchInCode_ = !scriptSearchInCode_;
        scriptFunctionScroll_ = 0;
        RebuildScriptFunctionList();
        overlayDirty_ = true;
        return true;
    }

    const float listX = panelX + 8.0f;
    const float listW = std::min(190.0f, panelW * 0.34f);
    const float columnsY = searchY + kScriptSearchHeight + kScriptSearchToColumnsGap;
    const float rowsY = columnsY + kScriptColumnHeaderHeight;
    const float pagerY = panelY + panelH - kScriptPanelBottomPadding;
    const std::size_t visibleRows = ScriptFunctionVisibleRows(logicalHeight);
    const float rowH = kScriptFunctionRowPitch;
    if (x >= listX && x < listX + listW && y >= rowsY && y < rowsY + visibleRows * rowH) {
        const std::size_t row = std::size_t((y - rowsY) / rowH);
        const std::size_t visibleIndex = scriptFunctionScroll_ + row;
        if (visibleIndex < scriptVisibleFunctions_.size())
            SelectScriptFunction(scriptVisibleFunctions_[visibleIndex]);
        overlayDirty_ = true;
        return true;
    }

    // Keep the small paging affordance for trackpads/mice without a wheel; the wheel works over either column.
    if (x >= listX && x < listX + listW && y >= pagerY) {
        const std::size_t maxScroll = scriptVisibleFunctions_.size() > visibleRows
            ? scriptVisibleFunctions_.size() - visibleRows : 0;
        if (x < listX + listW * 0.5f)
            scriptFunctionScroll_ = scriptFunctionScroll_ > visibleRows ? scriptFunctionScroll_ - visibleRows : 0;
        else
            scriptFunctionScroll_ = std::min(scriptFunctionScroll_ + visibleRows, maxScroll);
        overlayDirty_ = true;
        return true;
    }

    const float codeX = listX + listW + 12.0f;
    if (x >= codeX && y >= rowsY && y < pagerY) {
        const std::size_t row = std::size_t((y - rowsY) / kScriptCodeLinePitch);
        const std::size_t lineIndex = scriptCodeScroll_ + row;
        const float overlayScaleX = logicalWidth > 0 ? float(overlayWidth_) / float(logicalWidth) : 1.0f;
        const std::size_t charIndex = x > codeX && overlayScaleX > 0.0f
            ? std::size_t(((x - codeX) * overlayScaleX) / 6.0f) : 0;
        for (const ScriptCodeLink& link : scriptCodeLinks_) {
            if (link.lineIndex != lineIndex || link.displayStartChar == static_cast<std::size_t>(-1) ||
                charIndex < link.displayStartChar || charIndex >= link.displayEndChar) continue;
            if (link.kind == ScriptCodeLink::Kind::GotoLabel && link.targetLine < scriptCodeLines_.size()) {
                const std::size_t visibleRows = ScriptCodeVisibleRows(window_);
                const std::size_t maxScroll = scriptCodeLines_.size() > visibleRows
                    ? scriptCodeLines_.size() - visibleRows : 0;
                scriptCodeScroll_ = std::min(link.targetLine, maxScroll);
                scriptNavigationLine_ = link.targetLine;
                overlayDirty_ = true;
                return true;
            }
            if (link.kind == ScriptCodeLink::Kind::SceneObject && link.object) {
                SetSelectedObject(link.object, true);
                lastSelectionValidationNs_ = SDL_GetTicksNS();
                overlayDirty_ = true;
                return true;
            }
        }
    }
    return true;
}

bool ViewerWindow::HandleLayerClick(float x, float y) {
    int logicalWidth = 0, logicalHeight = 0;
    SDL_GetWindowSize(window_, &logicalWidth, &logicalHeight);
    if (hierarchySearchFocused_) {
        const float searchX = float(logicalWidth) - kHierarchyPanelWidth - 12.0f + 8.0f;
        const float searchY = kHierarchyPanelTop + kHierarchySearchTop;
        const bool remainsInSearch = hierarchyOpen_ && x >= searchX && x < searchX + kHierarchyPanelWidth - 16.0f &&
                                     y >= searchY && y < searchY + kHierarchySearchHeight;
        if (!remainsInSearch) {
            SDL_StopTextInput(window_);
            hierarchySearchFocused_ = false;
        }
    }
    if (HandleScriptPanelClick(x, y)) return true;
    if (logicalWidth <= 0 || logicalHeight <= 0) return false;

    // Layer panel: x=12, y=72, 300x204 logical pixels. Keep its hit target aligned with BuildOverlay.
    constexpr float panelX = 12.0f, panelY = 72.0f, panelW = 300.0f;
    constexpr float headerH = 22.0f, rowH = 18.0f;
    if (x >= panelX && x < panelX + panelW && y >= panelY && y < panelY + headerH + rowH * 10.0f) {
        if (y >= panelY + headerH) {
            const int row = int((y - panelY - headerH) / rowH);
            switch (row) {
            case 0: showObjectPicking_ = !showObjectPicking_; break;
            case 1: showTriggers_ = !showTriggers_; overlaySceneData_.reset(); break;
            case 2: showSpheres_ = !showSpheres_; overlaySceneData_.reset(); break;
            case 3: showEntities_ = !showEntities_; overlaySceneData_.reset(); break;
            case 4: showLinks_ = !showLinks_; overlaySceneData_.reset(); break;
            case 5: showOtherMarkers_ = !showOtherMarkers_; overlaySceneData_.reset(); break;
            case 6: showRooms_ = !showRooms_; overlaySceneData_.reset(); break;
            case 7: showWalls_ = !showWalls_; overlaySceneData_.reset(); break;
            case 8: showPortals_ = !showPortals_; overlaySceneData_.reset(); break;
            case 9: showLedges_ = !showLedges_; overlaySceneData_.reset(); break;
            default: break;
            }
            overlayDirty_ = true;
        }
        return true;
    }

    // The hierarchy and object properties share the right-hand inspector panel. Script pseudocode remains
    // independently visible in the lower-left panel, so selecting from the tree also updates its references.
    constexpr float rightW = 420.0f;
    const float rightX = float(logicalWidth) - rightW - 12.0f;
    const float rightY = 12.0f;
    const float rightH = hierarchyOpen_ ? HierarchyPanelLogicalHeight(logicalHeight) :
                         animationPanelOpen_ ? std::min(620.0f, std::max(470.0f, float(logicalHeight) - 24.0f)) : 470.0f;
    if (x < rightX || x >= rightX + rightW || y < rightY || y >= rightY + rightH) return false;

    if (hierarchyOpen_) {
        const float objectButtonX = rightX + rightW - 90.0f;
        const float refreshButtonX = rightX + rightW - 188.0f;
        if (y < rightY + kHierarchyHeaderHeight) {
            if (x >= objectButtonX) {
                hierarchyOpen_ = false;
                if (hierarchySearchFocused_) SDL_StopTextInput(window_);
                hierarchySearchFocused_ = false;
                overlayDirty_ = true;
            } else if (x >= refreshButtonX) {
                hierarchyRefreshPending_ = true;
            }
            return true;
        }

        const float searchX = rightX + 8.0f;
        const float searchY = rightY + kHierarchySearchTop;
        const float searchW = rightW - 16.0f;
        if (y >= searchY && y < searchY + kHierarchySearchHeight) {
            if (x >= searchX + searchW - 30.0f) {
                hierarchySearch_.clear();
                hierarchyScroll_ = 0;
                hierarchyRowsDirty_ = true;
                overlayDirty_ = true;
            } else {
                if (!hierarchySearchFocused_) SDL_StartTextInput(window_);
                hierarchySearchFocused_ = true;
                ClearMovementKeys();
                overlayDirty_ = true;
            }
            return true;
        }

        const float rowsY = rightY + kHierarchyRowsTop;
        const float footerY = rightY + rightH - kHierarchyFooterHeight;
        if (y >= rowsY && y < footerY) {
            const std::size_t row = std::size_t((y - rowsY) / kHierarchyRowPitch);
            const std::size_t visibleIndex = hierarchyScroll_ + row;
            if (visibleIndex < hierarchyVisibleIndices_.size()) {
                const std::size_t entryIndex = hierarchyVisibleIndices_[visibleIndex];
                if (entryIndex < hierarchyEntries_.size()) {
                    const auto& entry = hierarchyEntries_[entryIndex];
                    const float disclosureX = rightX + 8.0f + float(entry.depth) * 10.0f;
                    if (entry.childCount && hierarchySearch_.empty() && x < disclosureX + 22.0f) {
                        const ni::NiAVObject* object = entry.object.Get();
                        if (hierarchyExpanded_.contains(object)) hierarchyExpanded_.erase(object);
                        else hierarchyExpanded_.insert(object);
                        hierarchyRowsDirty_ = true;
                        overlayDirty_ = true;
                    } else {
                        if (hierarchySearchFocused_) SDL_StopTextInput(window_);
                        hierarchySearchFocused_ = false;
                        SetSelectedObject(entry.object.Get());
                        lastSelectionValidationNs_ = SDL_GetTicksNS();
                    }
                }
            }
            return true;
        }
        if (y >= footerY) return true;
        if (hierarchySearchFocused_) SDL_StopTextInput(window_);
        hierarchySearchFocused_ = false;
        return true;
    }

    if (y >= rightY && y < rightY + 24.0f && x >= rightX + rightW - 112.0f) {
        hierarchyOpen_ = true;
        if (hierarchyEntries_.empty() && lastScene_) RebuildSceneHierarchy(lastScene_);
        overlayDirty_ = true;
        return true;
    }
    if (!animationPanelOpen_ && y >= rightY + kInspectorScriptReferenceRowsTop &&
        y < rightY + kInspectorScriptReferenceRowsTop +
            kInspectorScriptReferenceVisibleRows * kInspectorScriptReferenceRowPitch) {
        const std::size_t row = std::size_t((y - (rightY + kInspectorScriptReferenceRowsTop)) /
                                            kInspectorScriptReferenceRowPitch);
        const std::size_t referenceIndex = scriptReferenceScroll_ + row;
        if (referenceIndex < scriptReferences_.size()) SelectScriptReference(referenceIndex);
        return true;
    }
    const float animationButtonY = animationPanelOpen_ ? rightY + 110.0f :
        rightY + rightH - kInspectorAnimationButtonBottomInset;
    if (y >= 44.0f && y < 74.0f) {
        if (x < rightX + 224.0f && selectedObject_) FocusSelection();
        else if (x >= rightX + 224.0f) ClearSelection();
    } else if (y >= 80.0f && y < 108.0f) {
        scriptPanelOpen_ = !scriptPanelOpen_;
        if (scriptPanelOpen_) {
            RebuildScriptFunctionList();
            FocusLastScriptTracepoint();
        }
        overlayDirty_ = true;
    } else if (y >= animationButtonY && y < animationButtonY + kInspectorAnimationButtonHeight) {
        animationPanelOpen_ = !animationPanelOpen_;
        if (animationPanelOpen_) animationEntriesDirty_ = true;
        overlayDirty_ = true;
    } else if (animationPanelOpen_) {
        const float listTop = rightY + 182.0f;
        const float controlTop = rightY + rightH - 76.0f;
        const float timelineTop = rightY + rightH - 34.0f;
        const float rowPitch = 22.0f;
        if (y >= listTop && y < controlTop - 32.0f) {
            const std::size_t row = std::size_t((y - listTop) / rowPitch);
            const std::size_t index = animationScroll_ + row;
            if (index < animationEntries_.size()) SelectAnimationEntry(index);
            return true;
        }
        if (y >= controlTop && y < controlTop + 28.0f) {
            if (x < rightX + 116.0f) {
                StartAnimationPreview(selectedAnimationEntry_);
            } else if (x < rightX + 250.0f) {
                if (animationPreviewActive_) {
                    animationPreviewPlaying_ = !animationPreviewPlaying_;
                    animationPreviewLastUpdateNs_ = SDL_GetTicksNS();
                }
            } else if (x < rightX + rightW - 8.0f) {
                if (animationPreviewActive_) StopAnimationPreview();
                else animationPreviewLoop_ = !animationPreviewLoop_;
            }
            overlayDirty_ = true;
            return true;
        }
        if (y >= timelineTop - 7.0f && y <= timelineTop + 12.0f && animationPreviewActive_) {
            const float left = rightX + 10.0f;
            const float width = std::max(1.0f, rightW - 20.0f);
            const float fraction = std::clamp((x - left) / width, 0.0f, 1.0f);
            animationPreviewTime_ = animationPreviewDuration_ * fraction;
            animationPreviewPlaying_ = false;
            animationPreviewLastUpdateNs_ = SDL_GetTicksNS();
            overlayDirty_ = true;
            return true;
        }
    }
    return true;
}

void ViewerWindow::PickObject(const game::LevelData* level, float x, float y) {
    if (!showObjectPicking_ || !level || !level->scene) return;
    int width = 0, height = 0;
    SDL_GetWindowSize(window_, &width, &height);
    if (width <= 0 || height <= 0) return;

    // The D3D11 presenter letterboxes a 2:1 rendered texture into the viewer window.
    const float viewAspect = 2.0f;
    float viewW = float(width), viewH = float(height), offsetX = 0.0f, offsetY = 0.0f;
    if (viewW / viewH > viewAspect) {
        viewW = viewH * viewAspect;
        offsetX = (float(width) - viewW) * 0.5f;
    } else {
        viewH = viewW / viewAspect;
        offsetY = (float(height) - viewH) * 0.5f;
    }
    if (x < offsetX || x >= offsetX + viewW || y < offsetY || y >= offsetY + viewH) return;

    if (!resources_ || !resources_->camera) return;
    const ni::NiCamera& camera = *resources_->camera;
    const float nx = ((x - offsetX) / viewW) * 2.0f - 1.0f;
    const float ny = 1.0f - ((y - offsetY) / viewH) * 2.0f;

    // Build the pick ray from the exact frustum and world axes used by NiCull/NiXBoxRenderer.
    // NiCamera is authoritative, including its near-plane clamp and any future viewport/aspect changes.
    const float frustumX = camera.frustum[0] + (nx + 1.0f) * 0.5f * (camera.frustum[1] - camera.frustum[0]);
    const float frustumY = camera.frustum[3] + (ny + 1.0f) * 0.5f * (camera.frustum[2] - camera.frustum[3]);
    const float nearDistance = std::max(camera.frustum[4], 0.1f);
    const Vec3 forward = ToVec3(camera.worldDir);
    const Vec3 right = ToVec3(camera.worldRight);
    const Vec3 up = ToVec3(camera.worldUp);
    const Vec3 direction = Normalize(Add(Add(forward, Scale(right, frustumX / nearDistance)),
                                         Scale(up, frustumY / nearDistance)));

    ViewerPickContext pick;
    pick.origin = ToVec3(camera.world.translate);
    pick.direction = direction;
    const ViewerPickVisibility visibility{showTriggers_, showSpheres_, showEntities_, showLinks_, showOtherMarkers_};
    CollectScenePickCandidates(level->scene.Get(), pick, visibility);
    // Test bounds-first so nearby visible meshes are considered before large/remote scene geometry. Unlike the
    // previous depth-first 500k-triangle cutoff, this prevents early scene branches starving later objects.
    std::stable_sort(pick.geometryCandidates.begin(), pick.geometryCandidates.end(),
                     [](const ViewerGeometryCandidate& a, const ViewerGeometryCandidate& b) {
                         if (a.boundHit != b.boundHit) return a.boundHit;
                         return a.boundDistance < b.boundDistance;
                     });
    for (const ViewerGeometryCandidate& candidate : pick.geometryCandidates) {
        if (pick.triangleTests >= kMaxPickTriangleTests) break;
        TestGeometryPick(candidate, pick);
    }
    const float bestGeometryDistance = pick.geometryTriangleObject ? pick.nearestGeometryTriangle : pick.nearestGeometryBound;
    ni::NiAVObject* selected = nullptr;
    if (pick.markerObject && pick.nearestMarker < bestGeometryDistance) selected = pick.markerObject;
    else if (pick.geometryTriangleObject) selected = pick.geometryTriangleObject;
    else selected = pick.geometryBoundObject;
    if (selectedObject_.Get() != selected) {
        SetSelectedObject(selected);
        lastSelectionValidationNs_ = SDL_GetTicksNS();
    }
}

void ViewerWindow::FocusSelection() {
    if (!selectedObject_ || animationPreviewActive_) return;
    const Vec3 center = ToVec3(selectedObject_->worldBound.center);
    const float radius = std::clamp(selectedObject_->worldBound.radius, 2.0f, 100000.0f);
    const Vec3 forward = Normalize(CameraForward(yaw_, pitch_));
    const float distance = std::clamp(radius * 2.8f, 8.0f, 10000.0f);
    cameraPosition_[0] = center.x - forward.x * distance;
    cameraPosition_[1] = center.y - forward.y * distance + radius * 0.35f;
    cameraPosition_[2] = center.z - forward.z * distance;
    sceneScale_ = std::max(radius * 8.0f, 250.0f);
    UpdateCameraFrustum();
    moveSpeed_ = std::clamp(radius * 0.35f, 1.0f, 10000.0f);
    LookAt(center.x, center.y, center.z);
    UpdateCameraTransform();
    lastCameraUpdateNs_ = SDL_GetTicksNS();
}

void ViewerWindow::BuildOverlay(const game::LevelData* level) {
    if (!window_ || !pendingWidth_ || !pendingHeight_) return;
    overlayWidth_ = std::max(pendingWidth_ / 2, 320u);
    overlayHeight_ = std::max(pendingHeight_ / 2, 180u);
    OverlayCanvas canvas(overlayWidth_, overlayHeight_);

    int logicalWidth = 0, logicalHeight = 0;
    SDL_GetWindowSize(window_, &logicalWidth, &logicalHeight);
    if (logicalWidth <= 0 || logicalHeight <= 0) return;
    const float sx = float(overlayWidth_) / float(logicalWidth);
    const float sy = float(overlayHeight_) / float(logicalHeight);
    const auto X = [&](float v) { return int(std::lround(v * sx)); };
    const auto Y = [&](float v) { return int(std::lround(v * sy)); };
    const auto R = [&](float v) { return std::max(1, int(std::lround(v * std::min(sx, sy)))); };

    const bool needWorldData = !animationPreviewActive_ &&
        (showTriggers_ || showSpheres_ || showEntities_ || showLinks_ || showOtherMarkers_ ||
         showRooms_ || showWalls_ || showPortals_ || showLedges_);
    ni::NiAVObject* scene = level ? level->scene.Get() : nullptr;
    const Uint64 nowNs = SDL_GetTicksNS();
    if (needWorldData && scene && (!overlaySceneData_ || overlaySceneData_->level != level ||
        overlaySceneData_->scene != scene || overlaySceneData_->edgeSetCount != level->edgeSets.size() ||
        nowNs - overlaySceneData_->builtAtNs >= 5'000'000'000)) {
        overlaySceneData_ = std::make_unique<ViewerOverlaySceneData>();
        RebuildViewerSceneData(level, scene, *overlaySceneData_);
    }

    // Match the presenter's letterboxed 2:1 scene rectangle; the UI and world overlays share one transparent layer.
    const float aspect = 2.0f;
    float sceneW = float(overlayWidth_), sceneH = float(overlayHeight_), sceneX = 0.0f, sceneY = 0.0f;
    if (sceneW / sceneH > aspect) {
        sceneW = sceneH * aspect;
        sceneX = (float(overlayWidth_) - sceneW) * 0.5f;
    } else {
        sceneH = sceneW / aspect;
        sceneY = (float(overlayHeight_) - sceneH) * 0.5f;
    }
    const ni::NiCamera* viewCamera = resources_ && resources_->camera ? resources_->camera.Get() : nullptr;
    auto Project = [&](Vec3 world, int& px, int& py) -> bool {
        if (!viewCamera) return false;
        const Vec3 delta = Sub(world, ToVec3(viewCamera->world.translate));
        const float depth = Dot(delta, ToVec3(viewCamera->worldDir));
        if (depth < viewCamera->frustum[4] || depth > viewCamera->frustum[5]) return false;

        // Use NiCamera's own world-to-screen projection. This is the same projection matrix, frustum,
        // camera basis and viewport used by VisitForCulling and NiXBoxRenderer for the rendered image.
        f32 screenX = 0.0f, screenY = 0.0f;
        if (!viewCamera->WorldPtToScreenPt({world.x, world.y, world.z}, screenX, screenY)) return false;
        if (!std::isfinite(screenX) || !std::isfinite(screenY)) return false;
        px = int(std::lround(sceneX + screenX * sceneW));
        py = int(std::lround(sceneY + (1.0f - screenY) * sceneH));
        return true;
    };
    auto DrawWorldLine = [&](Vec3 a, Vec3 b, u32 color) {
        if (!viewCamera) return;

        // Clip against the six actual NiCamera frustum planes before projection. This keeps partially
        // visible room/wall/portal/ledge edges on the viewport boundary instead of dropping them when
        // one endpoint happens to lie outside the camera frustum.
        const Vec3 originalA = a, originalB = b;
        float tEnter = 0.0f, tExit = 1.0f;
        for (const ni::NiPlane& plane : viewCamera->frustumPlanes) {
            const Vec3 normal = ToVec3(plane.normal);
            const float da = Dot(normal, originalA) - plane.constant;
            const float db = Dot(normal, originalB) - plane.constant;
            if (da < 0.0f && db < 0.0f) return;
            if (da < 0.0f) tEnter = std::max(tEnter, da / (da - db));
            else if (db < 0.0f) tExit = std::min(tExit, da / (da - db));
            if (tEnter > tExit) return;
        }
        a = Add(originalA, Scale(Sub(originalB, originalA), tEnter));
        b = Add(originalA, Scale(Sub(originalB, originalA), tExit));
        int x0, y0, x1, y1;
        if (Project(a, x0, y0) && Project(b, x1, y1)) canvas.Line(x0, y0, x1, y1, color);
    };
    auto DrawCircle = [&](Vec3 centre, float radius, int plane, u32 color) {
        constexpr int steps = 24;
        Vec3 previous{};
        for (int i = 0; i <= steps; ++i) {
            const float a = float(i) * 6.28318530718f / float(steps);
            Vec3 p = centre;
            if (plane == 0) p = Add(p, {std::cos(a) * radius, std::sin(a) * radius, 0});
            else if (plane == 1) p = Add(p, {std::cos(a) * radius, 0, std::sin(a) * radius});
            else p = Add(p, {0, std::cos(a) * radius, std::sin(a) * radius});
            if (i) DrawWorldLine(previous, p, color);
            previous = p;
        }
    };

    if (overlaySceneData_ && !animationPreviewActive_) {
        const auto drawSegments = [&](const std::vector<ViewerOverlaySceneData::Segment>& segments) {
            for (const auto& line : segments) DrawWorldLine(line.a, line.b, line.color);
        };
        if (showLedges_) drawSegments(overlaySceneData_->ledgeLines);
        if (showPortals_) drawSegments(overlaySceneData_->portalLines);
        if (showWalls_) drawSegments(overlaySceneData_->wallLines);
        if (showRooms_) drawSegments(overlaySceneData_->roomLines);

        for (const auto& marker : overlaySceneData_->markers) {
            const bool enabled = marker.kind == 0 ? showTriggers_ : marker.kind == 1 ? showSpheres_ :
                                 marker.kind == 2 ? showEntities_ : marker.kind == 3 ? showLinks_ : showOtherMarkers_;
            if (!enabled) continue;
            int x, y;
            if (!Project(marker.position, x, y)) continue;
            const int radius = marker.kind == 0 ? 5 : marker.kind == 1 ? 6 : 4;
            const int rr = R(float(radius));
            const u32 color = marker.color;
            int lastX = x + rr, lastY = y;
            for (int i = 1; i <= 12; ++i) {
                const float a = float(i) * 6.28318530718f / 12.0f;
                const int nextX = x + int(std::lround(std::cos(a) * rr));
                const int nextY = y + int(std::lround(std::sin(a) * rr));
                canvas.Line(lastX, lastY, nextX, nextY, color);
                lastX = nextX, lastY = nextY;
            }
            canvas.Line(x - rr - 2, y, x + rr + 2, y, color);
            canvas.Line(x, y - rr - 2, x, y + rr + 2, color);
        }
    }

    // Highlight selected objects with their real triangle edges. A selected parent NiNode outlines its visible
    // descendant meshes too, so hierarchy selections remain useful without falling back to a bounding sphere.
    if (selectedObject_ && !animationPreviewActive_) {
        const u32 highlight = kOverlaySelected;
        const ViewerPickVisibility layerVisibility{showTriggers_, showSpheres_, showEntities_, showLinks_, showOtherMarkers_};
        if (auto* marker = dynamic_cast<ni::NiUDSNode*>(selectedObject_.Get())) {
            const int kind = ClassifyViewerMarker(marker->name);
            if (kind >= 0 && MarkerLayerVisibleForPicking(kind, layerVisibility)) {
                const std::string& name = marker->name;
                const Vec3 size{std::abs(marker->velocity.x), std::abs(marker->velocity.y), std::abs(marker->velocity.z)};
                if (name.rfind("Sphere::", 0) == 0 || size.x <= 0.001f || size.y <= 0.001f || size.z <= 0.001f) {
                    const float radius = std::max({size.x, size.y, size.z, marker->worldBound.radius, 2.0f});
                    const Vec3 centre = ToVec3(marker->world.translate);
                    DrawCircle(centre, radius, 0, highlight);
                    DrawCircle(centre, radius, 1, highlight);
                    DrawCircle(centre, radius, 2, highlight);
                } else {
                    Vec3 corners[8];
                    for (int i = 0; i < 8; ++i) {
                        const ni::NiPoint3 local{(i & 1) ? size.x : -size.x, (i & 2) ? size.y : -size.y,
                                                 (i & 4) ? size.z : -size.z};
                        corners[i] = ToVec3(ni::TransformPointX87(marker->world.rotate, local, marker->world.scale,
                                                                   marker->world.translate));
                    }
                    constexpr int edges[12][2] = {{0,1},{0,2},{0,4},{1,3},{1,5},{2,3},{2,6},{3,7},{4,5},{4,6},{5,7},{6,7}};
                    for (const auto& edge : edges) DrawWorldLine(corners[edge[0]], corners[edge[1]], highlight);
                }
            }
        } else {
            constexpr std::size_t kMaxSelectedWireEdges = 60000;
            std::size_t totalEdges = 0;
            bool drewMeshWireframe = false;
            std::function<void(ni::NiAVObject*, int)> drawSelectedMeshes = [&](ni::NiAVObject* object, int depth) {
                if (!object || depth > 96 || totalEdges >= kMaxSelectedWireEdges || (object->flags & ni::kNiAVHidden)) return;
                if (auto* geometry = dynamic_cast<ni::NiGeometry*>(object); geometry && geometry->modelData) {
                    const bool triangleData = dynamic_cast<ni::NiTriShapeData*>(geometry->modelData.Get()) ||
                                              dynamic_cast<ni::NiTriStripsData*>(geometry->modelData.Get());
                    if (triangleData) {
                        std::vector<Vec3> worldVertices;
                        if (BuildGeometryWorldVertices(*geometry, worldVertices)) {
                            std::unordered_set<u64> drawnEdges;
                            auto addEdge = [&](u16 ia, u16 ib) {
                                if (ia >= worldVertices.size() || ib >= worldVertices.size() || ia == ib ||
                                    totalEdges >= kMaxSelectedWireEdges) return;
                                const u32 lo = std::min<u32>(ia, ib), hi = std::max<u32>(ia, ib);
                                const u64 key = (u64(lo) << 32) | u64(hi);
                                if (!drawnEdges.insert(key).second) return;
                                DrawWorldLine(worldVertices[ia], worldVertices[ib], highlight);
                                ++totalEdges;
                            };
                            const bool supported = ForEachGeometryTriangle(*geometry->modelData,
                                [&](u16 a, u16 b, u16 c) {
                                    addEdge(a, b); addEdge(b, c); addEdge(c, a);
                                    return totalEdges < kMaxSelectedWireEdges;
                                });
                            if (supported && !drawnEdges.empty()) drewMeshWireframe = true;
                        }
                    }
                }
                if (auto* node = dynamic_cast<ni::NiNode*>(object)) {
                    const auto& children = node->Children();
                    if (auto* sw = dynamic_cast<ni::NiSwitchNode*>(node)) {
                        if (sw->index >= 0 && size_t(sw->index) < children.size())
                            drawSelectedMeshes(children[size_t(sw->index)].Get(), depth + 1);
                    } else {
                        for (const auto& child : children) drawSelectedMeshes(child.Get(), depth + 1);
                    }
                }
            };
            drawSelectedMeshes(selectedObject_.Get(), 0);

            // A non-triangle object (or a node whose descendants contain no supported mesh data) gets a simple
            // axis-aligned bounds box rather than the confusing three-plane bounding sphere.
            if (!drewMeshWireframe) {
                const ni::NiBound& bound = selectedObject_->worldBound;
                const Vec3 c = ToVec3(bound.center);
                const float r = std::max(bound.radius, 2.0f);
                const Vec3 corners[8] = {{c.x-r,c.y-r,c.z-r},{c.x+r,c.y-r,c.z-r},
                                         {c.x-r,c.y+r,c.z-r},{c.x+r,c.y+r,c.z-r},
                                         {c.x-r,c.y-r,c.z+r},{c.x+r,c.y-r,c.z+r},
                                         {c.x-r,c.y+r,c.z+r},{c.x+r,c.y+r,c.z+r}};
                constexpr int edges[12][2] = {{0,1},{0,2},{0,4},{1,3},{1,5},{2,3},{2,6},{3,7},{4,5},{4,6},{5,7},{6,7}};
                for (const auto& edge : edges) DrawWorldLine(corners[edge[0]], corners[edge[1]], highlight);
            }
        }
    }

    // Compact layer panel. Labels deliberately match the category naming used by the browser viewer.
    const int panelX = X(12), panelY = Y(72), panelW = X(300), headerH = Y(22), rowH = Y(18);
    const int panelH = headerH + rowH * 10 + Y(4);
    canvas.FillRect(panelX, panelY, panelW, panelH, kOverlayPanel);
    canvas.Rect(panelX, panelY, panelW, panelH, kOverlayBorder);
    canvas.FillRect(panelX, panelY, panelW, headerH, kOverlayPanelHeader);
    canvas.Text(panelX + X(8), panelY + Y(7), "VIEW LAYERS  (1-0)", kOverlayText, 1, 28);
    const char* layerNames[10] = {"OBJECT PICK", "BOX TRIGGERS", "SPHERES", "ENTITIES", "LINKS",
                                  "OTHER MARKERS", "ROOMS", "WALLS", "PORTALS", "LEDGES"};
    const bool layerEnabled[10] = {showObjectPicking_, showTriggers_, showSpheres_, showEntities_, showLinks_,
                                   showOtherMarkers_, showRooms_, showWalls_, showPortals_, showLedges_};
    for (int i = 0; i < 10; ++i) {
        const int y = panelY + headerH + rowH * i;
        canvas.Text(panelX + X(8), y + Y(5), layerEnabled[i] ? "[X]" : "[ ]", layerEnabled[i] ? 0x76E6A5FFu : kOverlayMuted, 1, 3);
        canvas.Text(panelX + X(42), y + Y(5), layerNames[i], layerEnabled[i] ? kOverlayText : kOverlayMuted, 1, 24);
    }

    // The right-hand panel switches between object details and a searchable, expandable scene hierarchy.
    const int rightW = X(420), rightX = int(overlayWidth_) - rightW - X(12), rightY = Y(12);
    const float logicalRightH = hierarchyOpen_ ? HierarchyPanelLogicalHeight(logicalHeight) :
        animationPanelOpen_ ? std::min(620.0f, std::max(470.0f, float(logicalHeight) - 24.0f)) : 470.0f;
    const int rightH = Y(logicalRightH), titleH = Y(24);
    canvas.FillRect(rightX, rightY, rightW, rightH, kOverlayPanel);
    canvas.Rect(rightX, rightY, rightW, rightH, kOverlayBorder);
    canvas.FillRect(rightX, rightY, rightW, titleH, kOverlayPanelHeader);
    const char* rightPanelTitle = hierarchyOpen_ ? "SCENE HIERARCHY" :
        animationPanelOpen_ ? "ANIMATION INSPECTOR" : "OBJECT INSPECTOR";
    canvas.Text(rightX + X(8), rightY + Y(7), rightPanelTitle, kOverlayText, 1, 26);
    if (hierarchyOpen_) {
        const int objectButtonX = rightX + rightW - X(90);
        const int refreshButtonX = rightX + rightW - X(188);
        canvas.FillRect(refreshButtonX, rightY + Y(2), X(92), Y(20), 0x293747E8u);
        canvas.Rect(refreshButtonX, rightY + Y(2), X(92), Y(20), kOverlayBorder);
        canvas.Text(refreshButtonX + X(6), rightY + Y(8), "REFRESH", kOverlayText, 1, 10);
        canvas.FillRect(objectButtonX, rightY + Y(2), X(82), Y(20), 0x293747E8u);
        canvas.Rect(objectButtonX, rightY + Y(2), X(82), Y(20), kOverlayBorder);
        canvas.Text(objectButtonX + X(7), rightY + Y(8), "OBJECT", kOverlayText, 1, 8);

        const int searchX = rightX + X(8);
        const int searchY = rightY + Y(kHierarchySearchTop);
        const int searchW = rightW - X(16);
        const int searchH = Y(kHierarchySearchHeight);
        canvas.FillRect(searchX, searchY, searchW, searchH, hierarchySearchFocused_ ? 0x263C4CE8u : 0x202A35E8u);
        canvas.Rect(searchX, searchY, searchW, searchH, hierarchySearchFocused_ ? kOverlaySelected : kOverlayBorder);
        const std::string searchLabel = hierarchySearch_.empty() ? "SEARCH BY NAME..." : "> " + hierarchySearch_;
        canvas.Text(searchX + X(7), searchY + Y(9), ShortText(searchLabel, 30),
                    hierarchySearch_.empty() ? kOverlayMuted : kOverlayText, 1, 30);
        canvas.Text(searchX + searchW - X(18), searchY + Y(9), "X", kOverlaySelected, 1, 1);

        if (hierarchyRowsDirty_) {
            hierarchyVisibleIndices_.clear();
            hierarchyMatchCount_ = 0;
            if (hierarchySearch_.empty()) {
                for (std::size_t i = 0; i < hierarchyEntries_.size();) {
                    const auto& entry = hierarchyEntries_[i];
                    if (entry.parentIndex != static_cast<std::size_t>(-1) &&
                        !hierarchyExpanded_.contains(hierarchyEntries_[entry.parentIndex].object.Get())) {
                        i = hierarchyEntries_[entry.parentIndex].subtreeEnd;
                        continue;
                    }
                    hierarchyVisibleIndices_.push_back(i++);
                }
            } else {
                const std::string query = LowerAscii(hierarchySearch_);
                std::vector<u8> included(hierarchyEntries_.size(), 0);
                for (std::size_t i = 0; i < hierarchyEntries_.size(); ++i) {
                    const auto& entry = hierarchyEntries_[i];
                    if (entry.searchText.find(query) == std::string::npos) continue;
                    ++hierarchyMatchCount_;
                    std::size_t ancestor = i;
                    while (ancestor != static_cast<std::size_t>(-1)) {
                        included[ancestor] = 1;
                        ancestor = hierarchyEntries_[ancestor].parentIndex;
                    }
                }
                for (std::size_t i = 0; i < included.size(); ++i)
                    if (included[i]) hierarchyVisibleIndices_.push_back(i);
            }
            hierarchyRowsDirty_ = false;
        }

        const std::size_t visibleRows = HierarchyVisibleRowCount(logicalHeight);
        const std::size_t maxScroll = hierarchyVisibleIndices_.size() > visibleRows
            ? hierarchyVisibleIndices_.size() - visibleRows : 0;
        hierarchyScroll_ = std::min(hierarchyScroll_, maxScroll);
        char hierarchyStatus[96];
        if (hierarchySearch_.empty())
            std::snprintf(hierarchyStatus, sizeof hierarchyStatus, "%u NODES  |  %u VISIBLE%s",
                          unsigned(hierarchyEntries_.size()), unsigned(hierarchyVisibleIndices_.size()),
                          hierarchyTruncated_ ? "  |  LIMIT REACHED" : "");
        else
            std::snprintf(hierarchyStatus, sizeof hierarchyStatus, "%u MATCHES  |  %u NODES%s",
                          unsigned(hierarchyMatchCount_), unsigned(hierarchyEntries_.size()),
                          hierarchyTruncated_ ? "  |  LIMIT REACHED" : "");
        canvas.Text(rightX + X(8), rightY + Y(66), hierarchyStatus, kOverlayMuted, 1, 34);

        const int rowsY = rightY + Y(kHierarchyRowsTop);
        const int rowPitch = std::max(1, Y(kHierarchyRowPitch));
        for (std::size_t row = 0; row < visibleRows; ++row) {
            const std::size_t visibleIndex = hierarchyScroll_ + row;
            if (visibleIndex >= hierarchyVisibleIndices_.size()) break;
            const std::size_t entryIndex = hierarchyVisibleIndices_[visibleIndex];
            const auto& entry = hierarchyEntries_[entryIndex];
            ni::NiAVObject* object = entry.object.Get();
            if (!object) continue;
            const int rowY = rowsY + int(row) * rowPitch;
            const bool selected = selectedObject_.Get() == object;
            if (selected) canvas.FillRect(rightX + X(4), rowY, rightW - X(8), rowPitch, 0x31533FFFu);
            const int indent = X(std::min<unsigned>(unsigned(entry.depth) * 10u, 210u));
            const int labelX = rightX + X(8) + indent;
            if (entry.childCount) {
                const bool expanded = hierarchyExpanded_.contains(object) || !hierarchySearch_.empty();
                canvas.Text(labelX, rowY + Y(6), expanded ? "[-]" : "[+]",
                            expanded ? kOverlaySelected : kOverlayMuted, 1, 3);
            } else {
                canvas.Text(labelX, rowY + Y(6), " . ", kOverlayMuted, 1, 3);
            }
            const int availableChars = std::max(4, (rightW - indent - X(48)) / 6);
            canvas.Text(labelX + X(24), rowY + Y(6), ShortText(entry.displayText, std::size_t(availableChars)),
                        selected ? kOverlaySelected : kOverlayText, 1, availableChars);
        }
        if (hierarchyVisibleIndices_.empty())
            canvas.Text(rightX + X(12), rowsY + Y(8), hierarchySearch_.empty() ? "EMPTY SCENE" : "NO MATCHES",
                        kOverlayMuted, 1, 24);
        const int footerY = rightY + rightH - Y(kHierarchyFooterHeight);
        const std::string footer = hierarchyTruncated_ ? "TREE LIMIT 50000  |  R: REFRESH"
                                                       : "CLICK: SELECT  +/-: EXPAND  H: CLOSE";
        canvas.Text(rightX + X(8), footerY + Y(6), footer, kOverlayMuted, 1, 34);
    } else {
        const int treeButtonX = rightX + rightW - X(112);
        canvas.FillRect(treeButtonX, rightY + Y(2), X(104), Y(20), 0x293747E8u);
        canvas.Rect(treeButtonX, rightY + Y(2), X(104), Y(20), kOverlayBorder);
        canvas.Text(treeButtonX + X(7), rightY + Y(8), "TREE (H)", kOverlayText, 1, 10);
    }
    if (!hierarchyOpen_) {
    const int buttonY = rightY + Y(32), buttonH = Y(30);
    const int focusW = X(210), clearW = X(104);
    canvas.FillRect(rightX + X(8), buttonY, focusW, buttonH, selectedObject_ ? 0x31533FFFu : 0x29313AFFu);
    canvas.Rect(rightX + X(8), buttonY, focusW, buttonH, kOverlayBorder);
    canvas.Text(rightX + X(14), buttonY + Y(10), "FOCUS SELECTED (O)", selectedObject_ ? kOverlayText : kOverlayMuted, 1, 27);
    canvas.FillRect(rightX + X(224), buttonY, clearW, buttonH, 0x493438E8u);
    canvas.Rect(rightX + X(224), buttonY, clearW, buttonH, kOverlayBorder);
    canvas.Text(rightX + X(232), buttonY + Y(10), "CLEAR", kOverlayText, 1, 12);

    const int scriptButtonY = rightY + Y(68), scriptButtonH = Y(26);
    char scriptButtonLabel[80];
    std::snprintf(scriptButtonLabel, sizeof scriptButtonLabel, "SCRIPT REFERENCES: %u  (V)%s",
                  unsigned(scriptReferences_.size()),
                  scriptReferences_.size() > kInspectorScriptReferenceVisibleRows ? "  WHEEL" : "");
    canvas.FillRect(rightX + X(8), scriptButtonY, rightW - X(16), scriptButtonH,
                    scriptPanelOpen_ ? 0x31533FFFu : (scriptReferences_.empty() ? 0x29313AFFu : 0x28465AFFu));
    canvas.Rect(rightX + X(8), scriptButtonY, rightW - X(16), scriptButtonH, kOverlayBorder);
    canvas.Text(rightX + X(14), scriptButtonY + Y(9), scriptButtonLabel,
                scriptReferences_.empty() ? kOverlayMuted : kOverlayText, 1, 50);

    const int animationButtonY = animationPanelOpen_ ? rightY + Y(110) :
        rightY + rightH - Y(kInspectorAnimationButtonBottomInset);
    const int animationButtonH = Y(kInspectorAnimationButtonHeight);
    char animationButtonLabel[80];
    std::snprintf(animationButtonLabel, sizeof animationButtonLabel, "ANIMATIONS: %u  (N)",
                  unsigned(animationEntries_.size()));
    canvas.FillRect(rightX + X(8), animationButtonY, rightW - X(16), animationButtonH,
                    animationPanelOpen_ ? 0x31533FFFu : (animationEntries_.empty() ? 0x29313AFFu : 0x28465AFFu));
    canvas.Rect(rightX + X(8), animationButtonY, rightW - X(16), animationButtonH, kOverlayBorder);
    canvas.Text(rightX + X(14), animationButtonY + Y(9), animationButtonLabel,
                animationEntries_.empty() ? kOverlayMuted : kOverlayText, 1, 34);

    if (animationPanelOpen_) {
        const int listTop = rightY + Y(182);
        const int controlsTop = rightY + rightH - Y(76);
        const int timelineTop = rightY + rightH - Y(34);
        const int rowPitch = std::max(1, Y(22));
        const int availableRowsHeight = std::max(0, controlsTop - Y(32) - listTop);
        const int visibleRows = std::max(1, availableRowsHeight / rowPitch);
        const std::size_t maxScroll = animationEntries_.size() > std::size_t(visibleRows)
            ? animationEntries_.size() - std::size_t(visibleRows) : 0;
        animationScroll_ = std::min(animationScroll_, maxScroll);

        char summary[96];
        std::snprintf(summary, sizeof summary, "%u TRACKS  |  %s", unsigned(animationEntries_.size()),
                      selectedObject_ && !selectedObject_->name.empty() ? selectedObject_->name.c_str() : "NO OBJECT SELECTED");
        canvas.Text(rightX + X(8), rightY + Y(147), ShortText(summary, 52), kOverlayMuted, 1, 52);
        canvas.Text(rightX + X(8), rightY + Y(158), "J PREVIEW  K/SPACE PLAY  T LOOP  -/= SPEED  BACKSPACE RESET",
                    kOverlayMuted, 1, 54);

        for (int row = 0; row < visibleRows; ++row) {
            const std::size_t index = animationScroll_ + std::size_t(row);
            if (index >= animationEntries_.size()) break;
            const auto& entry = animationEntries_[index];
            const int rowY = listTop + row * rowPitch;
            const bool selected = index == selectedAnimationEntry_;
            if (selected) canvas.FillRect(rightX + X(4), rowY, rightW - X(8), rowPitch, 0x31533FFFu);
            const char* kind = entry.kind == AnimationEntry::Kind::LevelClip ? "CLIP" :
                               entry.kind == AnimationEntry::Kind::Flipbook ? "FLIP" : "CTRL";
            canvas.Text(rightX + X(10), rowY + Y(7), kind, selected ? kOverlaySelected : kOverlayMuted, 1, 4);
            canvas.Text(rightX + X(48), rowY + Y(7), ShortText(entry.label, 54),
                        selected ? kOverlaySelected : (entry.previewable ? kOverlayText : kOverlayMuted), 1, 54);
        }
        if (animationEntries_.empty()) {
            canvas.Text(rightX + X(12), listTop + Y(8), selectedObject_ ?
                        "NO ANIMATION CONTROLLERS FOUND" : "SELECT AN OBJECT TO INSPECT ANIMATIONS",
                        kOverlayMuted, 1, 40);
        }

        const int detailY = controlsTop - Y(32);
        const int eventY = controlsTop - Y(17);
        if (selectedAnimationEntry_ < animationEntries_.size()) {
            const auto& entry = animationEntries_[selectedAnimationEntry_];
            canvas.Text(rightX + X(8), detailY, ShortText(entry.details, 62), kOverlaySelected, 1, 62);
            std::string secondary = entry.runtimeState;
            if (entry.runtimeAnimation && level && level->animations) {
                bool stillOwned = false;
                for (const auto& owned : level->animations->list) {
                    if (owned.get() == entry.runtimeAnimation) { stillOwned = true; break; }
                }
                if (stillOwned) {
                    const auto* runtime = entry.runtimeAnimation;
                    const char* currentClip = runtime->CurrentClipName();
                    char state[128];
                    std::snprintf(state, sizeof state, "%s  %s  %s%s  T=%.2F  CLIP:%s",
                                  runtime->autoPlay ? "AUTO" : "SCRIPT",
                                  runtime->playing ? "PLAYING" : "STOPPED",
                                  runtime->loop ? "LOOP" : "ONCE", runtime->reverse ? " REV" : "",
                                  runtime->time, currentClip ? currentClip : "NONE");
                    secondary = state;
                }
            }
            if (!entry.textKeySummary.empty()) {
                if (!secondary.empty()) secondary += "  |  ";
                secondary += entry.textKeySummary;
            }
            if (secondary.empty()) secondary = animationPreviewStatus_;
            canvas.Text(rightX + X(8), eventY, ShortText(secondary, 62), kOverlayMuted, 1, 62);
        } else {
            canvas.Text(rightX + X(8), detailY, animationPreviewStatus_.empty() ?
                        "SELECT A TRACK TO INSPECT" : ShortText(animationPreviewStatus_, 62), kOverlayMuted, 1, 62);
            canvas.Text(rightX + X(8), eventY, "TEXT-KEY EVENTS ARE DISPLAYED, NOT DISPATCHED", kOverlayMuted, 1, 58);
        }

        const int buttonY = controlsTop;
        const int buttonH = Y(28);
        const int button1X = rightX + X(8), button1W = X(104);
        const int button2X = rightX + X(120), button2W = X(126);
        const int button3X = rightX + X(252), button3W = std::max(X(80), rightW - X(260));
        const bool canPreview = selectedAnimationEntry_ < animationEntries_.size() &&
                                animationEntries_[selectedAnimationEntry_].previewable;
        auto drawButton = [&](int x, int width, const char* label, bool enabled, bool active) {
            const u32 fill = active ? 0x31533FFFu : enabled ? 0x293747E8u : 0x202832D8u;
            canvas.FillRect(x, buttonY, width, buttonH, fill);
            canvas.Rect(x, buttonY, width, buttonH, kOverlayBorder);
            canvas.Text(x + X(7), buttonY + Y(10), label, enabled ? kOverlayText : kOverlayMuted, 1, 18);
        };
        drawButton(button1X, button1W, "PREVIEW (J)", canPreview, animationPreviewActive_);
        drawButton(button2X, button2W, animationPreviewPlaying_ ? "PAUSE (K)" : "PLAY (K)",
                   animationPreviewActive_, animationPreviewActive_ && animationPreviewPlaying_);
        drawButton(button3X, button3W, animationPreviewActive_ ? "STOP" : (animationPreviewLoop_ ? "LOOP [ON]" : "LOOP [OFF]"),
                   true, animationPreviewActive_);

        const float progress = animationPreviewActive_ && animationPreviewDuration_ > 0.0f
            ? std::clamp(animationPreviewTime_ / animationPreviewDuration_, 0.0f, 1.0f) : 0.0f;
        const int timelineX = rightX + X(10), timelineW = rightW - X(20);
        const int timelineY = timelineTop;
        canvas.FillRect(timelineX, timelineY, timelineW, Y(8), 0x202A35E8u);
        canvas.Rect(timelineX, timelineY, timelineW, Y(8), kOverlayBorder);
        canvas.FillRect(timelineX, timelineY, int(std::lround(float(timelineW) * progress)), Y(8), 0x48B982E8u);
        char timeLabel[96];
        std::snprintf(timeLabel, sizeof timeLabel, "%.2F / %.2F SEC  |  SPEED %.1FX  |  %s",
                      animationPreviewTime_, animationPreviewDuration_, animationPreviewSpeed_,
                      animationPreviewStatus_.c_str());
        canvas.Text(rightX + X(8), timelineTop + Y(12), ShortText(timeLabel, 64), kOverlayMuted, 1, 64);
    } else {
        const int referenceRowsY = rightY + Y(kInspectorScriptReferenceRowsTop);
        const int referenceRowPitch = std::max(1, Y(kInspectorScriptReferenceRowPitch));
        const std::size_t maxReferenceScroll = scriptReferences_.size() > kInspectorScriptReferenceVisibleRows
            ? scriptReferences_.size() - kInspectorScriptReferenceVisibleRows : 0;
        scriptReferenceScroll_ = std::min(scriptReferenceScroll_, maxReferenceScroll);
        std::size_t referenceRowsDrawn = 0;
        if (scriptReferences_.empty()) {
            canvas.Text(rightX + X(12), referenceRowsY + Y(5),
                        selectedObject_ ? "NO SCRIPT REFERENCES FOUND" : "SELECT AN OBJECT FOR SCRIPT REFERENCES",
                        kOverlayMuted, 1, 42);
            referenceRowsDrawn = 1;
        } else {
            for (std::size_t row = 0; row < kInspectorScriptReferenceVisibleRows; ++row) {
                const std::size_t referenceIndex = scriptReferenceScroll_ + row;
                if (referenceIndex >= scriptReferences_.size()) break;
                const auto& reference = scriptReferences_[referenceIndex];
                const int rowY = referenceRowsY + int(row) * referenceRowPitch;
                const bool selected = reference.functionIndex == selectedScriptFunction_;
                if (selected)
                    canvas.FillRect(rightX + X(4), rowY, rightW - X(8), referenceRowPitch, 0x31533FFFu);
                const std::string functionLabel = reference.functionName.empty()
                    ? "FUNCTION " + std::to_string(reference.functionIndex) : reference.functionName;
                const std::string label = ShortText(functionLabel, 36) + "  [" +
                                          ShortText(reference.matchedName, 18) + "]";
                canvas.Text(rightX + X(10), rowY + Y(5), selected ? ">" : " ",
                            selected ? kOverlaySelected : kOverlayMuted, 1, 1);
                canvas.Text(rightX + X(22), rowY + Y(5), label,
                            selected ? kOverlaySelected : kOverlayText, 1, 60);
                ++referenceRowsDrawn;
            }
        }

        int textY = referenceRowsY + int(referenceRowsDrawn) * referenceRowPitch + Y(7);
        const int detailBottom = rightY + rightH - Y(kInspectorAnimationButtonBottomInset + 8.0f);
        const int detailLineHeight = std::max(1, Y(17));
        const std::size_t availableDetailRows = textY < detailBottom
            ? std::size_t((detailBottom - textY) / detailLineHeight) : 0;
        if (selectedObject_) {
            if (selectionDetails_.empty() || nowNs - selectionDetailsUpdatedNs_ >= 500'000'000) {
                selectionDetails_ = DescribeSelectedObject(selectedObject_.Get());
                selectionDetailsUpdatedNs_ = nowNs;
            }
            const std::size_t detailCount = std::min({selectionDetails_.size(), std::size_t(17), availableDetailRows});
            for (std::size_t i = 0; i < detailCount; ++i) {
                canvas.Text(rightX + X(8), textY, selectionDetails_[i], i == 0 ? kOverlaySelected : kOverlayText, 1, 40);
                textY += detailLineHeight;
            }
        } else {
            const char* prompts[] = {"NO OBJECT SELECTED", "LEFT CLICK A MESH OR MARKER",
                                     "USE THE LAYER CHECKBOXES TO", "SHOW TRIGGERS / ROOMS / WALLS",
                                     "PORTALS AND LEDGE EDGES."};
            constexpr std::size_t promptCount = sizeof(prompts) / sizeof(prompts[0]);
            for (std::size_t i = 0; i < promptCount && i < availableDetailRows; ++i) {
                canvas.Text(rightX + X(12), textY, prompts[i], i == 0 ? kOverlayMuted : kOverlayText, 1, 40);
                textY += detailLineHeight;
            }
        }
    }
    } // !hierarchyOpen_: object details panel

    if (scriptPanelOpen_) {
        const float logicalPanelH = ScriptPanelLogicalHeight(logicalHeight);
        const float logicalPanelY = float(logicalHeight) - logicalPanelH - 12.0f;
        const float logicalPanelX = 12.0f;
        const float logicalPanelW = std::max(300.0f, float(logicalWidth) - 456.0f);
        const int scriptX = X(logicalPanelX), scriptY = Y(logicalPanelY);
        const int scriptW = X(logicalPanelW), scriptH = Y(logicalPanelH);
        const int scriptHeader = Y(kScriptPanelHeaderHeight);
        canvas.FillRect(scriptX, scriptY, scriptW, scriptH, kOverlayPanel);
        canvas.Rect(scriptX, scriptY, scriptW, scriptH, kOverlayBorder);
        canvas.FillRect(scriptX, scriptY, scriptW, scriptHeader, kOverlayPanelHeader);
        canvas.Text(scriptX + X(8), scriptY + Y(7), "SCRIPT PSEUDOCODE  [V CLOSE / WHEEL SCROLL]",
                    kOverlayText, 1, 68);
        canvas.Text(scriptX + scriptW - X(22), scriptY + Y(7), "X", kOverlaySelected, 1, 1);

        const int listX = scriptX + X(8);
        const int listW = X(std::min(190.0f, logicalPanelW * 0.34f));
        const float logicalSearchX = logicalPanelX + 8.0f;
        const float logicalSearchY = logicalPanelY + kScriptPanelHeaderHeight + kScriptPanelTopPadding;
        const float logicalSearchW = std::max(120.0f, std::min(320.0f, logicalPanelW - 140.0f));
        const int searchX = X(logicalSearchX), searchY = Y(logicalSearchY);
        const int searchW = X(logicalSearchW), searchH = Y(kScriptSearchHeight);
        canvas.FillRect(searchX, searchY, searchW, searchH, 0x18232EFFu);
        canvas.Rect(searchX, searchY, searchW, searchH, scriptSearchFocused_ ? kOverlaySelected : kOverlayBorder);
        const std::string searchLabel = scriptSearch_.empty() ? "SEARCH..." : "> " + scriptSearch_;
        const int searchTextChars = std::max(5, (searchW - X(24)) / 6);
        canvas.Text(searchX + X(5), searchY + Y(7), ShortText(searchLabel, std::size_t(searchTextChars)),
                    scriptSearch_.empty() ? kOverlayMuted : kOverlayText, 1, searchTextChars);
        canvas.Text(searchX + searchW - X(15), searchY + Y(7), "X", kOverlaySelected, 1, 1);

        const int toggleX = X(logicalSearchX + logicalSearchW + 10.0f);
        canvas.FillRect(toggleX, searchY, X(112), searchH, 0x18232EFFu);
        canvas.Rect(toggleX, searchY, X(112), searchH, scriptSearchInCode_ ? kOverlaySelected : kOverlayBorder);
        canvas.Text(toggleX + X(5), searchY + Y(7), scriptSearchInCode_ ? "[X] CODE" : "[ ] CODE",
                    scriptSearchInCode_ ? kOverlaySelected : kOverlayMuted, 1, 8);

        const int columnsY = searchY + Y(kScriptSearchHeight + kScriptSearchToColumnsGap);
        const int rowsY = columnsY + Y(kScriptColumnHeaderHeight);
        const int pagerY = scriptY + scriptH - Y(kScriptPanelBottomPadding);
        const int rowHeight = std::max(1, Y(kScriptFunctionRowPitch));
        const int visibleRows = int(ScriptFunctionVisibleRows(logicalHeight));
        const std::size_t maxFunctionScroll = scriptVisibleFunctions_.size() > std::size_t(visibleRows)
            ? scriptVisibleFunctions_.size() - std::size_t(visibleRows) : 0;
        if (scriptFunctionScroll_ > maxFunctionScroll) scriptFunctionScroll_ = maxFunctionScroll;
        canvas.Text(listX, columnsY + Y(4), "FUNCTIONS", kOverlaySelected, 1, 20);
        static const std::vector<script::ScriptFunctionInfo> emptyFunctions;
        const auto& functions = selectedScriptDebugInfo_ ? selectedScriptDebugInfo_->Functions() : emptyFunctions;
        const bool showVariables = logicalPanelW >= 650.0f;
        const float logicalVariablesW = showVariables
            ? ScriptVariableInspectorWidth(logicalPanelW, std::min(190.0f, logicalPanelW * 0.34f),
                                           scriptVariablePanelWidth_) : 0.0f;
        const int variablesX = showVariables
            ? scriptX + scriptW - X(logicalVariablesW + 8.0f) : scriptX + scriptW - X(8.0f);
        const int variablesW = showVariables ? X(logicalVariablesW) : 0;
        const int codeX = listX + listW + X(12);
        const int codeRight = showVariables ? variablesX - X(10) : scriptX + scriptW - X(8);
        const int codeW = std::max(X(80), codeRight - codeX);
        const int codeChars = std::max(10, codeW / 6);
        const bool hasSelectedFunction = selectedScriptDebugInfo_ && selectedScriptDebugInfo_->IsLoaded() &&
            selectedScriptFunction_ < functions.size();
        if (hasSelectedFunction) {
            const auto& function = functions[selectedScriptFunction_];
            char address[24];
            std::snprintf(address, sizeof address, " @ 0x%X", function.address);
            canvas.Text(codeX, columnsY + Y(4), ShortText(function.displayName + address, std::size_t(codeChars)),
                        kOverlaySelected, 1, codeChars);
        } else if (!selectedScriptDebugInfo_ || !selectedScriptDebugInfo_->IsLoaded()) {
            canvas.Text(codeX, columnsY + Y(4), "SCRIPT BYTECODE IS NOT AVAILABLE FOR THIS LEVEL.",
                        kOverlayMuted, 1, codeChars);
        } else {
            canvas.Text(codeX, columnsY + Y(4), "SELECT A FUNCTION TO VIEW ITS PSEUDOCODE.",
                        kOverlayMuted, 1, codeChars);
        }

        for (int row = 0; row < visibleRows; ++row) {
            const std::size_t visibleIndex = scriptFunctionScroll_ + std::size_t(row);
            if (visibleIndex >= scriptVisibleFunctions_.size()) break;
            const u32 functionIndex = scriptVisibleFunctions_[visibleIndex];
            if (functionIndex >= functions.size()) continue;
            const auto& function = functions[functionIndex];
            const int rowY = rowsY + row * rowHeight;
            const bool selected = functionIndex == selectedScriptFunction_;
            const bool referenced = std::any_of(scriptReferences_.begin(), scriptReferences_.end(),
                [&](const script::ScriptReferenceInfo& ref) { return ref.functionIndex == functionIndex; });
            if (selected) canvas.FillRect(listX - X(3), rowY - Y(1), listW - X(4), rowHeight, 0x31533FFFu);
            const int chars = std::max(8, listW / 6);
            canvas.Text(listX, rowY + Y(2), referenced ? "*" : " ",
                        referenced ? kOverlaySelected : kOverlayMuted, 1, 1);
            canvas.Text(listX + X(8), rowY + Y(2), ShortText(function.displayName, std::size_t(std::max(6, chars - 2))),
                        selected ? kOverlaySelected : kOverlayText, 1, std::max(6, chars - 2));
        }

        // Small list paging controls remain available in addition to mouse-wheel scrolling.
        canvas.FillRect(listX, pagerY, X(76), Y(18), 0x293747E8u);
        canvas.Rect(listX, pagerY, X(76), Y(18), kOverlayBorder);
        canvas.Text(listX + X(5), pagerY + Y(6), "UP", kOverlayText, 1, 6);
        canvas.Text(listX + X(42), pagerY + Y(6), "DOWN", kOverlayText, 1, 6);

        const int codeLineAdvance = std::max(Y(kScriptCodeLinePitch), 8);
        const int codeRows = std::max(1, int((pagerY - rowsY - Y(kScriptCodeBottomPadding)) / codeLineAdvance));
        const std::size_t maxCodeScroll = scriptCodeLines_.size() > std::size_t(codeRows)
            ? scriptCodeLines_.size() - std::size_t(codeRows) : 0;
        if (scriptCodeScroll_ > maxCodeScroll) scriptCodeScroll_ = maxCodeScroll;
        if (hasSelectedFunction) {
            for (int row = 0; row < codeRows; ++row) {
                const std::size_t lineIndex = scriptCodeScroll_ + std::size_t(row);
                if (lineIndex >= scriptCodeLines_.size()) break;
                const std::string& fullLine = scriptCodeLines_[lineIndex];
                std::string line = ShortText(fullLine, std::size_t(codeChars));
                const std::size_t visibleSourceChars = fullLine.size() > std::size_t(codeChars)
                    ? (codeChars > 3 ? std::size_t(codeChars - 3) : std::size_t(codeChars))
                    : fullLine.size();
                ScriptCodeLink* tailGotoLink = nullptr;
                for (ScriptCodeLink& link : scriptCodeLinks_) {
                    if (link.lineIndex != lineIndex) continue;
                    link.displayStartChar = link.displayEndChar = static_cast<std::size_t>(-1);
                    if (link.kind == ScriptCodeLink::Kind::GotoLabel && link.endChar > visibleSourceChars)
                        tailGotoLink = &link;
                }
                std::size_t preservedPrefixChars = visibleSourceChars;
                if (tailGotoLink) {
                    const std::size_t gotoStart = fullLine.rfind("goto ", tailGotoLink->startChar);
                    std::size_t suffixStart = gotoStart == std::string::npos ? tailGotoLink->startChar : gotoStart;
                    if (tailGotoLink->endChar - suffixStart > std::size_t(codeChars))
                        suffixStart = tailGotoLink->startChar;
                    const std::size_t suffixLength = tailGotoLink->endChar - suffixStart;
                    if (suffixLength <= std::size_t(codeChars)) {
                        const bool useEllipsis = std::size_t(codeChars) >= suffixLength + 3;
                        preservedPrefixChars = useEllipsis ? std::size_t(codeChars) - suffixLength - 3 : 0;
                        line = fullLine.substr(0, preservedPrefixChars);
                        if (useEllipsis) line += "...";
                        const std::size_t suffixDisplayStart = line.size();
                        line.append(fullLine, suffixStart, suffixLength);
                        tailGotoLink->displayStartChar = suffixDisplayStart + tailGotoLink->startChar - suffixStart;
                        tailGotoLink->displayEndChar = tailGotoLink->displayStartChar + tailGotoLink->endChar - tailGotoLink->startChar;
                    } else {
                        preservedPrefixChars = 0;
                    }
                }
                for (ScriptCodeLink& link : scriptCodeLinks_) {
                    if (link.lineIndex != lineIndex || &link == tailGotoLink) continue;
                    if (link.endChar <= preservedPrefixChars) {
                        link.displayStartChar = link.startChar;
                        link.displayEndChar = link.endChar;
                    }
                }
                const int lineY = rowsY + row * codeLineAdvance;
                const u32 bytecodeOffset = lineIndex < scriptCodeLineOffsets_.size()
                    ? scriptCodeLineOffsets_[lineIndex] : ~u32(0);
                const bool tracepoint = scriptProgram_ && bytecodeOffset != ~u32(0) &&
                    script::IsTracepointSet(scriptProgram_, bytecodeOffset);
                const bool lastHit = selectedScriptFunction_ == lastExecutedScriptFunction_ &&
                    bytecodeOffset != ~u32(0) && bytecodeOffset == lastExecutedScriptOffset_;
                const bool navigationTarget = lineIndex == scriptNavigationLine_;
                if (tracepoint)
                    canvas.FillRect(codeX - X(2), lineY - Y(1), codeW + X(2), codeLineAdvance, 0x6B5125A8u);
                if (lastHit)
                    canvas.FillRect(codeX - X(2), lineY - Y(1), codeW + X(2), codeLineAdvance, 0x246B48B8u);
                if (navigationTarget)
                    canvas.FillRect(codeX - X(2), lineY - Y(1), codeW + X(2), codeLineAdvance, 0x315D78B8u);
                if (tracepoint || lastHit || navigationTarget)
                    canvas.Text(codeX - X(10), lineY + Y(2), lastHit ? ">" : (navigationTarget ? "<" : "!"),
                                lastHit ? 0x8DF0BFFFu : (navigationTarget ? 0x91D9FFFFu : kOverlaySelected), 1, 1);
                std::size_t drawnThrough = 0;
                for (const ScriptCodeLink& link : scriptCodeLinks_) {
                    if (link.lineIndex != lineIndex || link.displayStartChar == static_cast<std::size_t>(-1) ||
                        link.displayStartChar >= line.size() || link.displayEndChar > line.size() ||
                        link.displayStartChar < drawnThrough) continue;
                    if (link.displayStartChar > drawnThrough) {
                        const std::string_view before(line.data() + drawnThrough, link.displayStartChar - drawnThrough);
                        canvas.Text(codeX + int(drawnThrough * 6), lineY, before, kOverlayText, 1,
                                    int(before.size()));
                    }
                    const std::string_view linked(line.data() + link.displayStartChar,
                                                  link.displayEndChar - link.displayStartChar);
                    const int linkX = codeX + int(link.displayStartChar * 6);
                    const int linkW = int(linked.size() * 6);
                    const bool gotoLabel = link.kind == ScriptCodeLink::Kind::GotoLabel;
                    const u32 linkFill = gotoLabel ? 0x24566FA8u : 0x5B4D24B8u;
                    const u32 linkColor = gotoLabel ? 0x91D9FFFFu : kOverlaySelected;
                    canvas.FillRect(linkX, lineY - Y(1), linkW, codeLineAdvance, linkFill);
                    canvas.Text(linkX, lineY, linked, linkColor, 1, int(linked.size()));
                    canvas.Line(linkX, lineY + Y(8), linkX + linkW - 1, lineY + Y(8), linkColor);
                    drawnThrough = link.displayEndChar;
                }
                if (drawnThrough < line.size()) {
                    const std::string_view after(line.data() + drawnThrough, line.size() - drawnThrough);
                    canvas.Text(codeX + int(drawnThrough * 6), lineY, after, kOverlayText, 1, int(after.size()));
                }
            }
        } else if (selectedScriptDebugInfo_ && selectedScriptDebugInfo_->IsLoaded() && scriptVisibleFunctions_.empty()) {
            canvas.Text(codeX, rowsY + Y(5), "NO FUNCTIONS MATCH THIS SEARCH.", kOverlayMuted, 1, codeChars);
        }

        if (showVariables) {
            const int splitterX = variablesX - X(6);
            const u32 splitterColor = scriptVariableSplitterDragging_ ? kOverlaySelected : kOverlayBorder;
            canvas.FillRect(splitterX - X(3), columnsY, X(6), pagerY - columnsY - Y(2),
                            scriptVariableSplitterDragging_ ? 0x6B8AA8A0u : 0x263647A0u);
            canvas.Line(splitterX, columnsY, splitterX, pagerY - Y(2), splitterColor);
            // The visible grip and its generous click target stay centered on the same logical divider.
            const int gripY = columnsY + Y(7);
            canvas.Line(splitterX - X(2), gripY, splitterX - X(2), gripY + Y(8), kOverlayMuted);
            canvas.Line(splitterX + X(2), gripY, splitterX + X(2), gripY + Y(8), kOverlayMuted);
            canvas.Text(variablesX, columnsY + Y(4), "LIVE VARIABLES", kOverlaySelected, 1,
                        std::max(8, variablesW / 6));
            // Lay out names and values as independently wrapped full-width lines. This prevents
            // long debug symbols from stealing the value column and ensures long strings remain inspectable.
            const int variableChars = std::max(12, (variablesW - X(12)) / 6);
            scriptVariableDisplayRows_.clear();
            auto appendWrapped = [&](std::string_view source, bool isValue) {
                const std::string prefix = isValue ? "= " : "";
                const std::string continuation = "  ";
                std::size_t position = 0;
                bool first = true;
                if (source.empty()) {
                    scriptVariableDisplayRows_.push_back({prefix, false, isValue});
                    return;
                }
                while (position < source.size() && scriptVariableDisplayRows_.size() < 2048) {
                    const std::string& leader = first ? prefix : continuation;
                    const std::size_t capacity = std::size_t(std::max(1, variableChars - int(leader.size())));
                    const std::size_t remaining = source.size() - position;
                    std::size_t count = std::min(capacity, remaining);
                    if (count < remaining) {
                        const std::size_t candidate = source.rfind(' ', position + count - 1);
                        if (candidate != std::string_view::npos && candidate > position + count / 2)
                            count = candidate - position + 1;
                    }
                    std::string line = leader;
                    line.append(source.substr(position, count));
                    scriptVariableDisplayRows_.push_back({std::move(line), false, isValue});
                    position += count;
                    first = false;
                }
            };

            for (const auto& variableRow : scriptVariableRows_) {
                if (scriptVariableDisplayRows_.size() >= 2048) break;
                if (variableRow.header) {
                    scriptVariableDisplayRows_.push_back({variableRow.text, true, false});
                } else {
                    appendWrapped(variableRow.text, false);
                    appendWrapped(variableRow.value, true);
                }
            }
            if (scriptVariableDisplayRows_.empty())
                scriptVariableDisplayRows_.push_back({"SELECT A FUNCTION", false, false});

            const std::size_t maxVariableScroll = scriptVariableDisplayRows_.size() > std::size_t(codeRows)
                ? scriptVariableDisplayRows_.size() - std::size_t(codeRows) : 0;
            if (scriptVariableScroll_ > maxVariableScroll) scriptVariableScroll_ = maxVariableScroll;
            for (int row = 0; row < codeRows; ++row) {
                const std::size_t index = scriptVariableScroll_ + std::size_t(row);
                if (index >= scriptVariableDisplayRows_.size()) break;
                const auto& displayRow = scriptVariableDisplayRows_[index];
                const int rowY = rowsY + row * codeLineAdvance;
                const u32 color = displayRow.header ? kOverlaySelected :
                    (displayRow.value ? kOverlaySelected : kOverlayMuted);
                canvas.Text(variablesX, rowY, displayRow.text, color, 1, variableChars);
            }
        }

        if (logicalPanelW > 500.0f) {
            const std::string countLabel = std::to_string(scriptVisibleFunctions_.size()) + "/" +
                std::to_string(functions.size()) + " FUNCTIONS";
            const int countX = toggleX + X(122);
            canvas.Text(countX, searchY + Y(7), countLabel, kOverlayMuted, 1,
                        std::max(8, (scriptX + scriptW - countX - X(8)) / 6));
        }
        if (selectedScriptDebugInfo_ && !selectedScriptDebugInfo_->HasSymbols())
            canvas.Text(codeX, pagerY + Y(6), "NO DBG SYMBOLS - RIGHT-CLICK CODE LINE TO TRACE", kOverlayMuted, 1,
                        std::max(10, codeChars));
        else
            canvas.Text(codeX, pagerY + Y(6), "RIGHT-CLICK LINE: TRACEPOINT (NO PAUSE)  |  GREEN: LAST HIT", kOverlayMuted, 1,
                        std::max(10, codeChars));
    }

    overlayPixels_ = std::move(canvas.pixels);
    ++overlayRevision_;
    overlayDirty_ = false;
}

void ViewerWindow::Render(const game::LevelData* level) {
    if (!Open() || !initialized_ || !resources_ || !renderer_ || !device_ || !resources_->target || !resources_->camera)
        return;
    ni::NiAVObject* scene = level ? level->scene.Get() : nullptr;
    game::Player* player = level ? level->player : nullptr;
    if (scene != lastScene_) {
        if (animationPreviewActive_) StopAnimationPreview();
        lastScene_ = scene;
        animationEntries_.clear();
        animationEntriesDirty_ = true;
        selectedAnimationEntry_ = animationScroll_ = 0;
        selectedObject_ = nullptr;
        selectionNeedsScriptUpdate_ = false;
        preserveScriptFunctionOnObjectSelection_ = false;
        selectionDetails_.clear();
        selectionDetailsUpdatedNs_ = 0;
        selectedScriptDebugInfo_.reset();
        scriptReferences_.clear();
        scriptReferenceScroll_ = 0;
        scriptCodeLines_.clear();
        scriptNavigationLine_ = static_cast<std::size_t>(-1);
        scriptSearch_.clear();
        if (scriptSearchFocused_) SDL_StopTextInput(window_);
        scriptSearchFocused_ = false;
        scriptSearchInCode_ = false;
        scriptVisibleFunctions_.clear();
        scriptFunctionScroll_ = scriptCodeScroll_ = 0;
        selectedScriptFunction_ = static_cast<std::size_t>(-1);
        scriptFunctionCodeCache_.clear();
        scriptSceneObjectLookup_.clear();
        scriptSceneLookupScene_ = nullptr;
        scriptCodeLinks_.clear();
        scriptPanelOpen_ = false;
        overlaySceneData_.reset();
        hierarchyEntries_.clear();
        hierarchyVisibleIndices_.clear();
        hierarchyExpanded_.clear();
        hierarchyScroll_ = 0;
        hierarchyMatchCount_ = 0;
        hierarchyRowsDirty_ = true;
        if (hierarchyOpen_ && scene) RebuildSceneHierarchy(scene);
        overlayDirty_ = true;
        pendingPick_ = false;
        if (scene) FrameScene(scene);
        UpdateTitle();
    }

    script::ScriptProgram* currentScriptProgram = level ? level->script : nullptr;
    if (currentScriptProgram != scriptProgram_) {
        scriptProgram_ = currentScriptProgram;
        scriptTracepointSequence_ = script::LatestTracepointHit().sequence;
        lastExecutedScriptFunction_ = ~u32(0);
        lastExecutedScriptOffset_ = ~u32(0);
        scriptVariableRows_.clear();
        scriptVariableDisplayRows_.clear();
        scriptVariableScroll_ = 0;
        overlayDirty_ = true;
    }

    const std::shared_ptr<script::ScriptDebugInfo> currentScriptDebugInfo = level ? level->scriptDebugInfo : nullptr;
    if (currentScriptDebugInfo != selectedScriptDebugInfo_) {
        selectedScriptDebugInfo_ = currentScriptDebugInfo;
        scriptReferences_.clear();
        scriptReferenceScroll_ = 0;
        scriptVisibleFunctions_.clear();
        scriptFunctionCodeCache_.clear();
        scriptFunctionLineOffsetCache_.clear();
        scriptCodeLines_.clear();
        scriptCodeLineOffsets_.clear();
        scriptCodeLinks_.clear();
        scriptNavigationLine_ = static_cast<std::size_t>(-1);
        scriptVariableRows_.clear();
        scriptVariableDisplayRows_.clear();
        scriptVariableScroll_ = 0;
        selectedScriptFunction_ = static_cast<std::size_t>(-1);
        scriptFunctionScroll_ = scriptCodeScroll_ = 0;
        if (scriptPanelOpen_) RebuildScriptFunctionList();
        overlayDirty_ = true;
    }

    // Retain only a numeric snapshot of the player pose for the viewer's button/hotkey. The viewer never moves or
    // changes the player object. The pointer is used only during this call while the active level owns it.
    if (player) {
        const ni::NiPoint3 p = player->GetWorldPosition();
        const ni::NiMatrix3 r = player->GetWorldRotation();
        playerPosition_[0] = p.x, playerPosition_[1] = p.y, playerPosition_[2] = p.z;
        playerForward_[0] = r.m[0][0], playerForward_[1] = r.m[1][0], playerForward_[2] = r.m[2][0];
        playerCameraDistance_ = player->cdef.cameraDistance;
        playerCameraHeight_ = player->cdef.cameraHeight;
        playerLookAtHeight_ = player->cdef.lookAtHeight;
        const bool wasAvailable = playerAvailable_;
        playerAvailable_ = true;
        if (!wasAvailable) UpdateTitle();
    } else if (playerAvailable_) {
        playerAvailable_ = false;
        UpdateTitle();
    }

    UpdateCameraMovement();
    if (animationPreviewActive_) UpdateAnimationPreview();

    if (!paused_) {
        UpdateCameraTransform();
        ni::NiRenderedTexture* target = resources_->target.Get();
        if (renderer_->SetRenderTarget(target)) {
            // Preserve renderer globals that the main game pass left behind. The viewer has its own camera and target;
            // it must not replace the HUD player's head/mask cameras or the gameplay camera's render state.
            ni::NiAccumulator* savedAccumulator = renderer_->GetAccumulator();
            ni::NiPropertyState* savedPropertyState = renderer_->propertyState;
            ni::NiDynamicEffectState* savedEffectState = renderer_->effectState;
            renderer_->BeginAuxiliaryDebug(wireframe_, lighting_);
            renderer_->ClearBuffer(nullptr, 5);        // clear this target's colour and depth, not the game back buffer
            ni::NiAVObject* renderScene = animationPreviewActive_ ? animationPreviewScene_.Get() : scene;
            if (renderScene) ni::VisitForCulling(*resources_->camera, renderScene, true);
            renderer_->EndAuxiliaryDebug();
            renderer_->SetAccumulator(savedAccumulator);
            renderer_->propertyState = savedPropertyState;
            renderer_->effectState = savedEffectState;
            renderer_->SetRenderTarget(nullptr);
        }
    }
    if (!animationPreviewActive_ && selectedObject_ && SDL_GetTicksNS() - lastSelectionValidationNs_ >= 2'000'000'000) {
        lastSelectionValidationNs_ = SDL_GetTicksNS();
        if (!FindObjectByAddress(scene, selectedObject_.Get())) {
            SetSelectedObject(nullptr);
            selectionNeedsScriptUpdate_ = false;
            overlayDirty_ = true;
        }
    }
    if (pendingPick_) {
        if (!animationPreviewActive_) PickObject(level, pendingPickX_, pendingPickY_);
        pendingPick_ = false;
    }
    if (selectionNeedsScriptUpdate_) {
        selectionNeedsScriptUpdate_ = false;
        UpdateSelectedScriptReferences(level);
        if (scriptPanelOpen_ && !preserveScriptFunctionOnObjectSelection_ && scriptSearch_.empty() &&
            !scriptReferences_.empty()) {
            SelectScriptFunction(scriptReferences_.front().functionIndex);
        }
        preserveScriptFunctionOnObjectSelection_ = false;
    }
    if (animationEntriesDirty_) UpdateSelectedAnimations(level);

    if (hierarchyOpen_ && scene && (hierarchyEntries_.empty() || hierarchyRefreshPending_))
        RebuildSceneHierarchy(scene);
    if (scriptPanelOpen_ && scene && scriptSceneLookupScene_ != scene)
        RebuildScriptSceneLookup(scene);
    UpdateScriptRuntimeDebug();
    BuildOverlay(level);

    int logicalWidth = 0, logicalHeight = 0;
    SDL_GetWindowSize(window_, &logicalWidth, &logicalHeight);
    const float scaleX = logicalWidth > 0 ? float(pendingWidth_) / float(logicalWidth) : 1.0f;
    const float scaleY = logicalHeight > 0 ? float(pendingHeight_) / float(logicalHeight) : 1.0f;
    const u32 buttonX = u32(std::lround(kTeleportButtonX * scaleX));
    const u32 buttonY = u32(std::lround(kTeleportButtonY * scaleY));
    const u32 buttonWidth = u32(std::lround(kTeleportButtonWidth * scaleX));
    const u32 buttonHeight = u32(std::lround(kTeleportButtonHeight * scaleY));
    renderer_->PresentRenderedTexture(*resources_->target, buttonX, buttonY, buttonWidth, buttonHeight,
                                      teleportHovered_, playerAvailable_, overlayPixels_, overlayWidth_,
                                      overlayHeight_, overlayRevision_);
}

}  // namespace fut::platform
