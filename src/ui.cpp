#include "midori/ui.hpp"
#include "midori/version.h"
#include "midori/app.hpp"
#include "midori/graphics.hpp"
#include "midori/history.hpp"
#include "midori/job.hpp"
#include "midori/layer.hpp"
#include "midori/log.hpp"
#include "midori/preferences.hpp"
#include "midori/text.hpp"
#include "midori/tile.hpp"
#include "midori/tool.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <ios>
#include <numbers>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>
#include <tracy/Tracy.hpp>

namespace Midori {

UiState gUiState{};

namespace {

constexpr float kFirstFrameSeconds = 1.0f / 60.0f;
// Past Dear ImGui's tooltip delay, so a tooltip shows under a pointer that stopped.
constexpr std::chrono::milliseconds kUiSettle{600};
constexpr float kFontSize = 15.0f; // DIPs

constexpr std::array<Text, std::to_underlying(BlendMode::Count_)> kBlendModeTexts = {
    Text::BlendNormal,      Text::BlendMultiply, Text::BlendAdd, Text::BlendScreen,
    Text::BlendNormalOkLab, Text::Erase,         Text::BlendMin, Text::BlendMax,
};
constexpr std::array<Text, kBrushInputCount> kBrushInputTexts = {
    Text::BrushInputPressure, Text::BrushInputTiltX,  Text::BrushInputTiltY,
    Text::BrushInputSpeed,    Text::BrushInputRandom,
};
constexpr std::array<Text, std::to_underlying(SelectionOp::Count_)> kSelectionOpTexts = {
    Text::SelectionReplace,   Text::SelectionAdd,     Text::SelectionSubtract,
    Text::SelectionIntersect, Text::SelectionExclude,
};
// ToolShape's, from Box: the shapes of a Selection.
constexpr std::array<Text, 2> kSelectionShapeTexts = {Text::Box, Text::Lasso};
constexpr std::array<Text, 3> kShapeTexts = {Text::ShapePath, Text::Box, Text::Lasso};
constexpr std::array<Text, std::to_underlying(EyedropperSource::Count_)> kEyedropperSourceTexts = {
    Text::EyedropperCanvas,
    Text::EyedropperLayer,
};
constexpr std::array<Text, std::to_underlying(CanvasFilter::Count_)> kFilterTexts = {
    Text::FilterNearest,  Text::FilterBilinear, Text::FilterBicubic,
    Text::FilterMitchell, Text::FilterLanczos2, Text::FilterLanczos3,
};

// For Combo, which takes the names as one array.
template<std::size_t N>
[[nodiscard]] std::array<const char*, N> TextsGet(const std::array<Text, N>& texts) noexcept {
    std::array<const char*, N> names{};
    for (std::size_t i = 0; i < N; ++i) {
        names[i] = TextGet(texts[i]);
    }
    return names;
}

void ActionRequestPush(Window window, ActionId action, std::uint32_t arg = 0) noexcept {
    gAppState.actionRequests.push_back(ActionRequest{.arg = arg, .action = action, .window = window});
}

// The keys of the first binding of `action` with `arg`, "" when none.
[[nodiscard]] const char* BindingKeys(ActionId action, std::uint32_t arg) noexcept {
    const KeymapState& keymap = gAppState.keymap;
    for (std::size_t i = 0; i < keymap.bindings.size(); ++i) {
        if (keymap.bindings[i].action == action && keymap.bindings[i].arg == arg) {
            return keymap.keys[i].c_str();
        }
    }
    return "";
}

// Runs `action` from a menu: its keys on the right, greyed out while blocked, the reason shown on hover.
void MenuAction(Window window, Text label, ActionId action, bool selected = false, std::uint32_t arg = 0) noexcept {
    const Text blocked = ActionBlocked(window, action, arg);
    if (ImGui::MenuItem(TextLabel(label), BindingKeys(action, arg), selected, blocked == Text::Count_)) {
        ActionRequestPush(window, action, arg);
    }
    if (blocked != Text::Count_ && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("%s", TextGet(blocked));
    }
}

// "Radius (F)###radius": the text with the keys of the action's first binding, its id the text's. On the stack, as it
// is made every frame.
[[nodiscard]] std::array<char, 256> ShortcutLabel(Text text, ActionId action) noexcept {
    std::array<char, 256> label{};
    const char* keys = KeymapKeys(gAppState.keymap, action);
    if (*keys == '\0') {
        std::format_to_n(label.data(), label.size() - 1, "{}", TextLabel(text));
    } else {
        std::format_to_n(label.data(), label.size() - 1, "{} ({})###{}", TextGet(text), keys,
                         kTexts[std::to_underlying(text)].key);
    }
    return label;
}

[[nodiscard]] ImGuiKey ImGuiKeyOffset(ImGuiKey first, Key key, Key firstKey) noexcept {
    return static_cast<ImGuiKey>(first + (std::to_underlying(key) - std::to_underlying(firstKey)));
}

[[nodiscard]] ImGuiKey ImGuiKeyFromKey(Key key) noexcept {
    if (key >= Key::A && key <= Key::Z) {
        return ImGuiKeyOffset(ImGuiKey_A, key, Key::A);
    }
    if (key >= Key::Num0 && key <= Key::Num9) {
        return ImGuiKeyOffset(ImGuiKey_0, key, Key::Num0);
    }
    if (key >= Key::F1 && key <= Key::F24) {
        return ImGuiKeyOffset(ImGuiKey_F1, key, Key::F1);
    }
    if (key >= Key::NumPad0 && key <= Key::NumPad9) {
        return ImGuiKeyOffset(ImGuiKey_Keypad0, key, Key::NumPad0);
    }
    switch (key) {
        case Key::Escape:
            return ImGuiKey_Escape;
        case Key::Tab:
            return ImGuiKey_Tab;
        case Key::CapsLock:
            return ImGuiKey_CapsLock;
        case Key::Backspace:
            return ImGuiKey_Backspace;
        case Key::Enter:
            return ImGuiKey_Enter;
        case Key::Space:
            return ImGuiKey_Space;
        case Key::Insert:
            return ImGuiKey_Insert;
        case Key::Delete:
            return ImGuiKey_Delete;
        case Key::Home:
            return ImGuiKey_Home;
        case Key::End:
            return ImGuiKey_End;
        case Key::PageUp:
            return ImGuiKey_PageUp;
        case Key::PageDown:
            return ImGuiKey_PageDown;
        case Key::Left:
            return ImGuiKey_LeftArrow;
        case Key::Right:
            return ImGuiKey_RightArrow;
        case Key::Up:
            return ImGuiKey_UpArrow;
        case Key::Down:
            return ImGuiKey_DownArrow;
        case Key::Minus:
            return ImGuiKey_Minus;
        case Key::Equal:
            return ImGuiKey_Equal;
        case Key::LeftBracket:
            return ImGuiKey_LeftBracket;
        case Key::RightBracket:
            return ImGuiKey_RightBracket;
        case Key::Backslash:
            return ImGuiKey_Backslash;
        case Key::Semicolon:
            return ImGuiKey_Semicolon;
        case Key::Apostrophe:
            return ImGuiKey_Apostrophe;
        case Key::Grave:
            return ImGuiKey_GraveAccent;
        case Key::Comma:
            return ImGuiKey_Comma;
        case Key::Period:
            return ImGuiKey_Period;
        case Key::Slash:
            return ImGuiKey_Slash;
        case Key::NumPadDecimal:
            return ImGuiKey_KeypadDecimal;
        case Key::NumPadDivide:
            return ImGuiKey_KeypadDivide;
        case Key::NumPadMultiply:
            return ImGuiKey_KeypadMultiply;
        case Key::NumPadSubtract:
            return ImGuiKey_KeypadSubtract;
        case Key::NumPadAdd:
            return ImGuiKey_KeypadAdd;
        case Key::NumPadEnter:
            return ImGuiKey_KeypadEnter;
        case Key::NumLock:
            return ImGuiKey_NumLock;
        case Key::ScrollLock:
            return ImGuiKey_ScrollLock;
        case Key::PrintScreen:
            return ImGuiKey_PrintScreen;
        case Key::Pause:
            return ImGuiKey_Pause;
        case Key::Menu:
            return ImGuiKey_Menu;
        case Key::LeftShift:
            return ImGuiKey_LeftShift;
        case Key::RightShift:
            return ImGuiKey_RightShift;
        case Key::LeftCtrl:
            return ImGuiKey_LeftCtrl;
        case Key::RightCtrl:
            return ImGuiKey_RightCtrl;
        case Key::LeftAlt:
            return ImGuiKey_LeftAlt;
        case Key::RightAlt:
            return ImGuiKey_RightAlt;
        case Key::LeftSuper:
            return ImGuiKey_LeftSuper;
        case Key::RightSuper:
            return ImGuiKey_RightSuper;
        default:
            return ImGuiKey_None;
    }
}

[[nodiscard]] ImGuiMouseButton ImGuiButtonFromButton(Button button) noexcept {
    switch (button) {
        case Button::Left:
            return ImGuiMouseButton_Left;
        case Button::Right:
            return ImGuiMouseButton_Right;
        case Button::Middle:
            return ImGuiMouseButton_Middle;
        case Button::Unknown:
            break;
    }
    return -1;
}

[[nodiscard]] ImGuiMouseSource ImGuiSourceFromDevice(Device device) noexcept {
    return device == kDeviceSystem ? ImGuiMouseSource_Mouse : ImGuiMouseSource_Pen;
}

[[nodiscard]] Window EventWindow(const Event& event) noexcept {
    switch (event.type) {
        case EventType::WindowResize:
            return event.windowResize.window;
        case EventType::WindowFocus:
            return event.windowFocus.window;
        case EventType::WindowClose:
            return event.windowClose.window;
        case EventType::WindowDestroy:
            return event.windowDestroy.window;
        case EventType::Key:
            return event.key.window;
        case EventType::Text:
            return event.text.window;
        case EventType::Button:
            return event.button.window;
        case EventType::Pointer:
            return event.pointer.window;
        case EventType::Wheel:
            return event.wheel.window;
        case EventType::Unknown:
            break;
    }
    return kWindowInvalid;
}

// The curve over [min, max], 0 at the bottom, its points marked when `points`.
void CurveDraw(ImDrawList* draw, ImVec2 min, ImVec2 max, const Curve& curve, bool points) noexcept {
    const float width = max.x - min.x;
    const float height = max.y - min.y;
    draw->AddRectFilled(min, max, ImGui::GetColorU32(ImGuiCol_FrameBg), ImGui::GetStyle().FrameRounding);
    for (int i = 1; i < 4; ++i) {
        const float t = static_cast<float>(i) / 4.0f;
        draw->AddLine(ImVec2(min.x + (t * width), min.y), ImVec2(min.x + (t * width), max.y),
                      ImGui::GetColorU32(ImGuiCol_Border));
        draw->AddLine(ImVec2(min.x, min.y + (t * height)), ImVec2(max.x, min.y + (t * height)),
                      ImGui::GetColorU32(ImGuiCol_Border));
    }
    constexpr int kSegments = 48;
    std::array<ImVec2, kSegments + 1> line{};
    for (int i = 0; i <= kSegments; ++i) {
        const float x = static_cast<float>(i) / kSegments;
        line[static_cast<std::size_t>(i)] = ImVec2(min.x + (x * width), max.y - (CurveEval(curve, x) * height));
    }
    draw->AddPolyline(line.data(), static_cast<int>(line.size()), ImGui::GetColorU32(ImGuiCol_PlotLines),
                      std::max(1.0f, ImGui::GetFontSize() / 10.0f), ImDrawFlags_None);
    if (!points) {
        return;
    }
    for (std::uint32_t i = 0; i < curve.count; ++i) {
        draw->AddCircleFilled(ImVec2(min.x + (curve.points[i].x * width), max.y - (curve.points[i].y * height)),
                              ImGui::GetFontSize() * 0.25f, ImGui::GetColorU32(ImGuiCol_SliderGrabActive));
    }
}

// A click adds a point, a drag moves the one under it, a right-click removes it. The first and last points stay at
// x 0 and 1, and the others between their neighbours, so the curve stays valid.
void CurveEdit(Curve& curve) noexcept {
    constexpr float kGap = 0.01f;
    const float side = ImGui::GetFontSize() * 12.0f;
    ImGui::InvisibleButton("##edit", ImVec2(side, side));
    const ImVec2 min = ImGui::GetItemRectMin();
    const ImVec2 max = ImGui::GetItemRectMax();
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const CurvePoint at{
        .x = std::clamp((mouse.x - min.x) / side, 0.0f, 1.0f),
        .y = std::clamp((max.y - mouse.y) / side, 0.0f, 1.0f),
    };
    int hovered = -1;
    float nearest = ImGui::GetFontSize() * 0.6f;
    for (std::uint32_t i = 0; i < curve.count; ++i) {
        const float distance =
            std::hypot(min.x + (curve.points[i].x * side) - mouse.x, max.y - (curve.points[i].y * side) - mouse.y);
        if (distance < nearest) {
            nearest = distance;
            hovered = static_cast<int>(i);
        }
    }
    ImGuiStorage* storage = ImGui::GetStateStorage();
    const ImGuiID draggingId = ImGui::GetID("##dragging");
    int dragging = storage->GetInt(draggingId, -1);
    if (ImGui::IsItemActivated()) {
        dragging = hovered;
        if (dragging < 0 && curve.count < kCurvePointsMax) {
            std::uint32_t next = 1;
            while (next < curve.count - 1 && curve.points[next].x < at.x) {
                ++next;
            }
            if (at.x > curve.points[next - 1].x + kGap && at.x < curve.points[next].x - kGap) {
                std::copy_backward(curve.points.begin() + next, curve.points.begin() + curve.count,
                                   curve.points.begin() + curve.count + 1);
                curve.points[next] = at;
                ++curve.count;
                dragging = static_cast<int>(next);
            }
        }
    }
    if (ImGui::IsItemActive() && dragging >= 0) {
        const auto i = static_cast<std::uint32_t>(dragging);
        CurvePoint& point = curve.points[i];
        point.y = at.y;
        if (i == 0 || i == curve.count - 1) {
            point.x = i == 0 ? 0.0f : 1.0f;
        } else {
            point.x = std::clamp(at.x, curve.points[i - 1].x + kGap, curve.points[i + 1].x - kGap);
        }
    } else {
        dragging = -1;
    }
    if (ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Right) && hovered > 0
        && hovered < static_cast<int>(curve.count) - 1) {
        std::copy(curve.points.begin() + hovered + 1, curve.points.begin() + curve.count,
                  curve.points.begin() + hovered);
        --curve.count;
        dragging = -1;
    }
    storage->SetInt(draggingId, dragging);
    CurveDraw(ImGui::GetWindowDrawList(), min, max, curve, true);
    if (ImGui::Button(TextLabel(Text::CurveReset))) {
        curve = Curve{};
    }
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + side);
    ImGui::TextDisabled("%s", TextGet(Text::CurveHelp));
    ImGui::PopTextWrapPos();
}

// The curve drawn as wide as `width`, a frame high; a click on it opens its editor.
void CurveButton(Curve& curve, float width) noexcept {
    ImGui::InvisibleButton("##curve", ImVec2(width, ImGui::GetFrameHeight()));
    if (ImGui::IsItemClicked()) {
        ImGui::OpenPopup("##curveEdit");
    }
    CurveDraw(ImGui::GetWindowDrawList(), ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), curve, false);
    if (ImGui::BeginPopup("##curveEdit")) {
        CurveEdit(curve);
        ImGui::EndPopup();
    }
}

void BrushEdit(Window window, BrushState& brush, const ToolShader& shader) noexcept {
    ZoneScopedN("BrushEdit");
    // The brush's params, named by its source and not translated: each with the inputs that drive it, every one through
    // its own curve to a share of the value. Then its curves and its textures.
    const MdslBrush& source = shader.brush;
    const auto inputNames = TextsGet(kBrushInputTexts);
    if (!ImGui::BeginTable("##params", 3, ImGuiTableFlags_SizingStretchProp)) {
        return;
    }
    ImGui::TableSetupColumn("##name", ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch, 2.0f);
    ImGui::TableSetupColumn("##inputs", ImGuiTableColumnFlags_WidthStretch, 1.0f);
    const auto name = [](const std::string& text) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(text.c_str());
        ImGui::TableNextColumn();
    };
    for (std::size_t i = 0; i < source.params.size(); ++i) {
        const MdslParam& param = source.params[i];
        BrushParam& value = brush.params[i];
        ImGui::PushID(static_cast<int>(i));
        name(param.name);
        // A range over two decades, like a size, gets a logarithmic slider so its small values stay reachable.
        const bool logarithmic = param.min > 0.0f && param.max >= 100.0f * param.min;
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::SliderScalarN("##value", ImGuiDataType_Float, value.value.data(),
                             static_cast<int>(MdslComponents(param.type)), &param.min, &param.max, "%.3g",
                             logarithmic ? ImGuiSliderFlags_Logarithmic : ImGuiSliderFlags_None);
        ImGui::TableNextColumn();
        std::string used;
        for (std::size_t input = 0; input < kBrushInputCount; ++input) {
            if (BrushParamUses(value, static_cast<BrushInput>(input))) {
                used += used.empty() ? inputNames[input] : std::format(" × {}", inputNames[input]);
            }
        }
        if (used.empty()) {
            used = TextGet(Text::BrushInputNone);
        }
        if (ImGui::Button(std::format("{}###inputs", used).c_str(), ImVec2(-FLT_MIN, 0.0f))) {
            ImGui::OpenPopup("##inputsEdit");
        }
        ImGui::SetItemTooltip("%s", TextGet(Text::BrushInput));
        if (ImGui::BeginPopup("##inputsEdit")) {
            float curveAt = 0.0f;
            for (const char* inputName : inputNames) {
                curveAt = std::max(curveAt, ImGui::CalcTextSize(inputName).x);
            }
            curveAt += ImGui::GetFrameHeight() + (ImGui::GetStyle().ItemInnerSpacing.x * 2.0f);
            for (std::size_t input = 0; input < kBrushInputCount; ++input) {
                ImGui::PushID(static_cast<int>(input));
                const auto bit = static_cast<std::uint8_t>(1u << input);
                bool on = (value.inputs & bit) != 0;
                if (ImGui::Checkbox(inputNames[input], &on)) {
                    value.inputs = static_cast<std::uint8_t>(on ? value.inputs | bit : value.inputs & ~bit);
                }
                if (on) {
                    ImGui::SameLine(curveAt + ImGui::GetStyle().WindowPadding.x);
                    CurveButton(value.curves[input], ImGui::GetFontSize() * 8.0f);
                }
                ImGui::PopID();
            }
            ImGui::EndPopup();
        }
        ImGui::PopID();
    }
    for (std::size_t i = 0; i < source.curves.size(); ++i) {
        ImGui::PushID(static_cast<int>(kMdslParamFloatsMax + i));
        name(source.curves[i].name);
        CurveButton(brush.curves[i], ImGui::GetContentRegionAvail().x);
        ImGui::PopID();
    }
    for (std::size_t i = 0; i < source.textures.size(); ++i) {
        const BrushTextureState& texture = shader.textures[i];
        ImGui::PushID(static_cast<int>(kMdslParamFloatsMax + kMdslCurvesMax + i));
        name(source.textures[i].name);
        const std::string file =
            texture.path.empty() ? std::string(TextGet(Text::BrushTextureNone)) : PathUtf8(texture.path.filename());
        if (ImGui::Button(std::format("{}###texture", file).c_str(), ImVec2(-FLT_MIN, 0.0f))) {
            ActionRequestPush(window, ActionId::BrushTexture, static_cast<std::uint32_t>(i));
        }
        if (!texture.error.empty()) {
            ImGui::TableNextColumn();
            ImGui::TextColored(ImVec4(0.9f, 0.31f, 0.27f, 1.0f), "(!)");
            ImGui::SetItemTooltip("%s", texture.error.c_str());
        }
        ImGui::PopID();
    }
    ImGui::EndTable();
}

#if !defined(MIDORI_DEBUG)
// A square button with a circular arrow, for reading a file again.
bool ReloadButton(const char* id) noexcept {
    const float size = ImGui::GetFrameHeight();
    const bool pressed = ImGui::Button(id, ImVec2(size, size));
    const ImVec2 min = ImGui::GetItemRectMin();
    const ImVec2 center(min.x + (size * 0.5f), min.y + (size * 0.5f));
    const float radius = size * 0.26f;
    const float head = size * 0.14f;
    const ImU32 color = ImGui::GetColorU32(ImGuiCol_Text);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    // Clockwise from the right to the top, the arrow pointing on along the circle.
    draw->PathArcTo(center, radius, 0.0f, 1.5f * std::numbers::pi_v<float>, 16);
    draw->PathStroke(color, std::max(1.0f, size * 0.08f), ImDrawFlags_None);
    const ImVec2 end(center.x, center.y - radius);
    draw->AddTriangleFilled(ImVec2(end.x + head, end.y), ImVec2(end.x - (head * 0.5f), end.y - head),
                            ImVec2(end.x - (head * 0.5f), end.y + head), color);
    return pressed;
}
#endif

// Where the tool's shader comes from, and why it, or its last change, does not paint yet.
void BrushSourceEdit(Window window, const ToolShader& source) noexcept {
    const std::string name =
        source.path.empty() ? std::string(TextGet(Text::BrushBuiltIn)) : PathUtf8(source.path.filename());
    // The example brushes, picked like any brush file.
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo("##source", name.c_str())) {
        const std::vector<std::filesystem::path>& examples = gAppState.brushExamples;
        for (std::size_t i = 0; i < examples.size(); ++i) {
            ImGui::PushID(static_cast<int>(i));
            if (ImGui::Selectable(PathUtf8(examples[i].filename()).c_str(), examples[i] == source.path)) {
                ActionRequestPush(window, ActionId::BrushExample, static_cast<std::uint32_t>(i));
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    if (ImGui::Button(TextLabel(Text::BrushOpen))) {
        ActionRequestPush(window, ActionId::BrushOpen);
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(source.path.empty() || gAppState.stroke.canvas != kCanvasInvalid);
    if (ImGui::Button(TextLabel(Text::BrushBuiltIn))) {
        ActionRequestPush(window, ActionId::BrushBuiltIn);
    }
    ImGui::EndDisabled();
#if !defined(MIDORI_DEBUG)
    // Debug builds read it again whenever its file changes.
    ImGui::SameLine();
    ImGui::BeginDisabled(ActionBlocked(window, ActionId::BrushReload, 0) != Text::Count_);
    if (ReloadButton("##reload")) {
        ActionRequestPush(window, ActionId::BrushReload);
    }
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("%s", TextGet(Text::BrushReload));
#endif
    if (source.compiling || source.ready) {
        ImGui::TextDisabled("%s", TextGet(Text::BrushCompiling));
    }
    if (!source.error.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(230, 80, 70, 255));
        ImGui::TextWrapped("%s", source.error.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::Separator();
}

// Golden-ratio steps from blue, so neighbouring ids stay apart.
[[nodiscard]] ImVec4 TagColor(float hue, float alpha) noexcept {
    ImVec4 color(0.0f, 0.0f, 0.0f, alpha);
    ImGui::ColorConvertHSVtoRGB(hue, 0.65f, 1.0f, color.x, color.y, color.z);
    return color;
}

// The tag's color; a click opens a hue slider.
void TagSwatch(Window window, const CanvasState& canvas, std::uint32_t tag, float size) noexcept {
    if (ImGui::ColorButton("##color", TagColor(canvas.tagHues[tag], 1.0f),
                           ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoPicker, ImVec2(size, size))) {
        ImGui::OpenPopup("##hue");
    }
    ImGui::SetItemTooltip("%s", TextGet(Text::TagHueTip));
    if (ImGui::BeginPopup("##hue")) {
        float degrees = canvas.tagHues[tag] * 360.0f;
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12.0f);
        if (ImGui::SliderFloat(TextLabel(Text::TagHue), &degrees, 0.0f, 360.0f, "%.0f")) {
            AppTagHue(window, tag, degrees / 360.0f);
        }
        ImGui::EndPopup();
    }
}

// Null when the window shows no canvas.
[[nodiscard]] CanvasState* WindowCanvasGet(Window window) noexcept {
    const CanvasView view = AppWindowView(window);
    return view == kCanvasViewInvalid ? nullptr : &gAppState.canvases[gAppState.canvasViews[view].canvas];
}

// The tag's name, or the field renaming it after a double click; a right click offers to delete it. True when clicked
// once.
bool TagNameRow(Window window, const CanvasState& canvas, std::uint32_t tag, bool selected) noexcept {
    if (gUiState.tagRenaming[window] == static_cast<int>(tag)) {
        static_assert(sizeof(gUiState.tagRename[0]) == kTagNameLenMax);
        auto& text = gUiState.tagRename[window];
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (!ImGui::IsAnyItemActive()) {
            ImGui::SetKeyboardFocusHere();
        }
        const bool entered = ImGui::InputText("##rename", text.data(), text.size(),
                                              ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
        if (entered) {
            AppTagRename(window, tag, text.data());
        }
        if (entered || ImGui::IsItemDeactivated()) {
            gUiState.tagRenaming[window] = -1;
        }
        return false;
    }
    const bool clicked =
        ImGui::Selectable(canvas.tagNames[tag].data(), selected, ImGuiSelectableFlags_AllowDoubleClick);
    if (ImGui::BeginPopupContextItem("##tagMenu")) {
        if (ImGui::MenuItem(TextLabel(Text::TagDelete))) {
            ActionRequestPush(window, ActionId::TagDelete, tag);
        }
        ImGui::EndPopup();
    }
    if (!clicked) {
        return false;
    }
    if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
        gUiState.tagRenaming[window] = static_cast<int>(tag);
        gUiState.tagRename[window] = canvas.tagNames[tag];
        return false;
    }
    return true;
}

// The window's canvas's tags: a check makes the Tag tool edit and show one, a double click renames it.
void TagsEdit(Window window) noexcept {
    CanvasState* found = WindowCanvasGet(window);
    if (!found) {
        ImGui::TextDisabled("%s", TextGet(Text::NoCanvas));
        return;
    }
    CanvasState& canvas = *found;
    ImGui::SeparatorText(TextGet(Text::Tags));
    ImGui::SetItemTooltip("%s", TextGet(Text::TagsTip));
    if (canvas.tags == 0) {
        ImGui::TextDisabled("%s", TextGet(Text::NoTags));
    }
    const float swatch = ImGui::GetFrameHeight();
    for (std::uint32_t tag = 0; tag < kTagMax; ++tag) {
        const std::uint64_t bit = std::uint64_t{1} << tag;
        if ((canvas.tags & bit) == 0) {
            continue;
        }
        ImGui::PushID(static_cast<int>(tag));
        bool checked = (canvas.tagsChecked & bit) != 0;
        if (ImGui::Checkbox("##checked", &checked)) {
            canvas.tagsChecked ^= bit;
        }
        ImGui::SameLine();
        TagSwatch(window, canvas, tag, swatch);
        ImGui::SameLine();
        if (TagNameRow(window, canvas, tag, false)) {
            canvas.tagsChecked ^= bit;
        }
        ImGui::PopID();
    }
    ImGui::BeginDisabled(canvas.tags == ~std::uint64_t{0});
    if (ImGui::Button(TextLabel(Text::TagNew))) {
        AppTagNew(window);
    }
    ImGui::EndDisabled();
}

// The window's canvas's tags, each with how many separate places it covers. Picking one shows its nearest place,
// Ctrl+click adds it to the selection or removes it; tag.next and tag.previous go through the places carrying every
// selected tag. A double click renames.
void TagsWindow(Window window) noexcept {
    ZoneScopedN("TagsWindow");
    if (!ImGui::Begin(TextLabel(Text::Tags), &gUiState.tagsShown[window])) {
        ImGui::End();
        return;
    }
    CanvasState* canvas = WindowCanvasGet(window);
    if (!canvas) {
        ImGui::TextDisabled("%s", TextGet(Text::NoCanvas));
        ImGui::End();
        return;
    }
    ImGui::BeginDisabled(canvas->tags == ~std::uint64_t{0});
    if (ImGui::Button(TextLabel(Text::TagNew))) {
        AppTagNew(window);
    }
    ImGui::EndDisabled();
    for (const auto [text, action] : {std::pair{Text::TagNextButton, ActionId::TagNext},
                                      std::pair{Text::TagPreviousButton, ActionId::TagPrevious}}) {
        ImGui::SameLine();
        ImGui::BeginDisabled(ActionBlocked(window, action, 0) != Text::Count_);
        if (ImGui::Button(TextLabel(text))) {
            ActionRequestPush(window, action);
        }
        ImGui::EndDisabled();
    }
    ImGui::Separator();
    if (canvas->tags == 0) {
        ImGui::TextDisabled("%s", TextGet(Text::NoTags));
    }
    const float swatch = ImGui::GetTextLineHeight();
    for (std::uint32_t tag = 0; tag < kTagMax; ++tag) {
        if ((canvas->tags & (std::uint64_t{1} << tag)) == 0) {
            continue;
        }
        ImGui::PushID(static_cast<int>(tag));
        TagSwatch(window, *canvas, tag, swatch);
        ImGui::SameLine();
        ImGui::TextDisabled("%3d", static_cast<int>(std::ranges::count(canvas->tagIslands, tag, &TagIsland::tag)));
        ImGui::SetItemTooltip("%s", TextGet(Text::TagZonesTip));
        ImGui::SameLine();
        if (TagNameRow(window, *canvas, tag, (canvas->tagsSelected & (std::uint64_t{1} << tag)) != 0)) {
            ActionRequestPush(window, ImGui::GetIO().KeyCtrl ? ActionId::TagToggle : ActionId::TagSelect, tag);
        }
        ImGui::PopID();
    }
    ImGui::End();
}

[[nodiscard]] std::string ExportZoneLabel(const ExportZone& zone) noexcept {
    std::string name = ExportZoneFileName(zone);
    return name.empty() ? TextFormat(Text::ExportZoneName, zone.id) : name;
}

[[nodiscard]] std::vector<ExportZonePreset>& CustomExportPresets() noexcept {
    static bool loaded = false;
    static std::vector<ExportZonePreset> presets;
    if (!loaded) {
        presets = ExportZonePresetsLoad();
        loaded = true;
    }
    return presets;
}

[[nodiscard]] const char* ExportUnitSuffix(ExportZoneUnit unit) noexcept {
    switch (unit) {
        case ExportZoneUnit::Px:
            return "px";
        case ExportZoneUnit::Mm:
            return "mm";
        case ExportZoneUnit::Cm:
            return "cm";
        case ExportZoneUnit::In:
            return "in";
    }
    return "px";
}

[[nodiscard]] std::string ExportZoneDimensionSummary(const ExportZone& zone) noexcept {
    if (zone.unit == ExportZoneUnit::Px) {
        return std::format("{}x{} px", zone.width, zone.height);
    }
    const double w = ExportZonePxToUnit(zone.width, zone.unit, zone.ppi);
    const double h = ExportZonePxToUnit(zone.height, zone.unit, zone.ppi);
    return std::format("{:.1f}x{:.1f} {} @ {:.0f} PPI", w, h, ExportUnitSuffix(zone.unit), zone.ppi);
}

// Edits 4-sided insets (in canvas pixels on `insets`, displayed in `unit` via `ppi`). Returns true on edit.
bool ExportZoneInsetsEditor(const char* idPrefix, ExportZoneInsets& insets, ExportZoneUnit unit, float ppi,
                            bool& linked) noexcept {
    ImGui::PushID(idPrefix);
    bool changed = false;
    const float spacing = ImGui::GetStyle().ItemInnerSpacing.x;
    const float halfWidth = std::max(1.0f, (ImGui::GetContentRegionAvail().x - spacing) * 0.5f);
    const bool isPx = unit == ExportZoneUnit::Px;
    const float speed = isPx ? 1.0f : 0.1f;
    const char* fmt = isPx ? "%.0f" : "%.2f";

    ImGui::Checkbox(TextLabel(Text::ExportZoneLinkSides), &linked);

    auto editSide = [&](const char* label, float& pxVal, float width) -> bool {
        float val = static_cast<float>(ExportZonePxToUnit(pxVal, unit, ppi));
        ImGui::SetNextItemWidth(width);
        const std::string fieldFmt = std::format("{} {}", label, fmt);
        if (ImGui::DragFloat(std::format("##{}", label).c_str(), &val, speed, 0.0f, 10000.0f, fieldFmt.c_str(),
                             ImGuiSliderFlags_AlwaysClamp)) {
            const float newPx = std::max(0.0f, static_cast<float>(ExportZoneUnitToPx(val, unit, ppi)));
            if (linked) {
                insets.top = newPx;
                insets.right = newPx;
                insets.bottom = newPx;
                insets.left = newPx;
            } else {
                pxVal = newPx;
            }
            return true;
        }
        return false;
    };

    changed |= editSide("T", insets.top, halfWidth);
    ImGui::SameLine(0.0f, spacing);
    changed |= editSide("B", insets.bottom, halfWidth);
    changed |= editSide("L", insets.left, halfWidth);
    ImGui::SameLine(0.0f, spacing);
    changed |= editSide("R", insets.right, halfWidth);
    ImGui::PopID();
    return changed;
}

// Edits one export zone's preset, resolution/units/PPI, bleed, inner guides, position, output path and background.
void ExportZoneInspector(Window window, CanvasState& canvas, ExportZone& zone) noexcept {
    ImGui::PushID(static_cast<int>(zone.id));
    const float spacing = ImGui::GetStyle().ItemInnerSpacing.x;
    const float halfWidth = std::max(1.0f, (ImGui::GetContentRegionAvail().x - spacing) * 0.5f);

    // Presets (built-in + custom)
    ImGui::TextUnformatted(TextGet(Text::ExportZonePreset));
    auto& customPresets = CustomExportPresets();
    const auto& builtInPresets = ExportZoneBuiltInPresets();
    const float saveBtnWidth =
        ImGui::CalcTextSize(TextGet(Text::ExportZonePresetSave)).x + (ImGui::GetStyle().FramePadding.x * 2.0f);
    ImGui::SetNextItemWidth(std::max(1.0f, ImGui::GetContentRegionAvail().x - saveBtnWidth - spacing));
    if (ImGui::BeginCombo("##preset", TextGet(Text::ExportZonePreset))) {
        for (const ExportZonePreset& preset : builtInPresets) {
            if (ImGui::Selectable(preset.name.c_str())) {
                ExportZoneApplyPreset(zone, preset);
                canvas.modified = true;
            }
        }
        if (!customPresets.empty()) {
            ImGui::Separator();
            std::size_t removeIdx = customPresets.size();
            for (std::size_t i = 0; i < customPresets.size(); ++i) {
                ImGui::PushID(static_cast<int>(i));
                const float delW = ImGui::CalcTextSize("X").x + (ImGui::GetStyle().FramePadding.x * 2.0f);
                if (ImGui::Selectable(customPresets[i].name.c_str(), false, ImGuiSelectableFlags_AllowOverlap,
                                      ImVec2(std::max(1.0f, ImGui::GetContentRegionAvail().x - delW - spacing), 0.0f))) {
                    ExportZoneApplyPreset(zone, customPresets[i]);
                    canvas.modified = true;
                }
                ImGui::SameLine(0.0f, spacing);
                if (ImGui::SmallButton("X")) {
                    removeIdx = i;
                }
                ImGui::PopID();
            }
            if (removeIdx < customPresets.size()) {
                customPresets.erase(customPresets.begin() + static_cast<std::ptrdiff_t>(removeIdx));
                static_cast<void>(ExportZonePresetsSave(customPresets));
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine(0.0f, spacing);
    if (ImGui::Button(TextLabel(Text::ExportZonePresetSave))) {
        ImGui::OpenPopup("##savePresetPopup");
    }
    if (ImGui::BeginPopup("##savePresetPopup")) {
        static std::array<char, 128> presetNameBuf{};
        ImGui::SetNextItemWidth(180.0f);
        const bool enter = ImGui::InputTextWithHint("##presetName", TextGet(Text::ExportZonePresetNameHint),
                                                    presetNameBuf.data(), presetNameBuf.size(),
                                                    ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        const bool clicked = ImGui::Button(TextLabel(Text::ExportZonePresetSave));
        if ((enter || clicked) && presetNameBuf[0] != '\0') {
            std::string name(presetNameBuf.data());
            ExportZonePreset captured = ExportZonePresetFromZone(zone, name);
            auto existing = std::ranges::find(customPresets, name, &ExportZonePreset::name);
            if (existing != customPresets.end()) {
                *existing = std::move(captured);
            } else {
                customPresets.push_back(std::move(captured));
            }
            static_cast<void>(ExportZonePresetsSave(customPresets));
            presetNameBuf = {};
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    // Resolution, units, PPI & aspect ratio lock
    ImGui::TextUnformatted(TextGet(Text::ExportZoneResolution));
    constexpr std::array<const char*, 4> kUnitLabels = {"px", "mm", "cm", "in"};
    int unitIdx = static_cast<int>(zone.unit);
    ImGui::SetNextItemWidth(halfWidth);
    if (ImGui::Combo("##unit", &unitIdx, kUnitLabels.data(), static_cast<int>(kUnitLabels.size()))) {
        zone.unit = static_cast<ExportZoneUnit>(unitIdx);
        canvas.modified = true;
    }
    ImGui::SameLine(0.0f, spacing);
    float ppi = zone.ppi;
    ImGui::SetNextItemWidth(halfWidth);
    if (ImGui::DragFloat("##ppi", &ppi, 1.0f, kExportZonePpiMin, kExportZonePpiMax, "%.0f PPI",
                         ImGuiSliderFlags_AlwaysClamp)) {
        const float newPpi = ExportZoneClampPpi(ppi);
        if (zone.unit != ExportZoneUnit::Px && newPpi != zone.ppi) {
            // Keep physical dimensions constant when changing PPI in physical units.
            const double ratio = static_cast<double>(newPpi) / static_cast<double>(zone.ppi);
            const auto scalePx = [&](double px) {
                return std::clamp(static_cast<std::int64_t>(std::llround(px * ratio)), std::int64_t{1},
                                  static_cast<std::int64_t>(kPlatformImageSideMax));
            };
            zone.width = static_cast<std::uint32_t>(scalePx(zone.width));
            zone.height = static_cast<std::uint32_t>(scalePx(zone.height));
            zone.bleed.top = static_cast<float>(zone.bleed.top * ratio);
            zone.bleed.right = static_cast<float>(zone.bleed.right * ratio);
            zone.bleed.bottom = static_cast<float>(zone.bleed.bottom * ratio);
            zone.bleed.left = static_cast<float>(zone.bleed.left * ratio);
            for (ExportZoneGuide& g : zone.guides) {
                g.insets.top = static_cast<float>(g.insets.top * ratio);
                g.insets.right = static_cast<float>(g.insets.right * ratio);
                g.insets.bottom = static_cast<float>(g.insets.bottom * ratio);
                g.insets.left = static_cast<float>(g.insets.left * ratio);
            }
        }
        zone.ppi = newPpi;
        canvas.modified = true;
    }

    const double aspect = static_cast<double>(zone.width) / std::max(1.0, static_cast<double>(zone.height));
    if (zone.unit == ExportZoneUnit::Px) {
        int width = static_cast<int>(zone.width);
        int height = static_cast<int>(zone.height);
        ImGui::SetNextItemWidth(halfWidth);
        if (ImGui::DragInt("##width", &width, 1.0f, 1, static_cast<int>(kPlatformImageSideMax), "W %d",
                           ImGuiSliderFlags_AlwaysClamp)) {
            zone.width = static_cast<std::uint32_t>(std::clamp(width, 1, static_cast<int>(kPlatformImageSideMax)));
            if (zone.lockAspectRatio) {
                zone.height = static_cast<std::uint32_t>(
                    std::clamp(static_cast<std::int64_t>(std::llround(static_cast<double>(zone.width) / aspect)),
                               std::int64_t{1}, static_cast<std::int64_t>(kPlatformImageSideMax)));
            }
            canvas.modified = true;
        }
        ImGui::SameLine(0.0f, spacing);
        ImGui::SetNextItemWidth(halfWidth);
        if (ImGui::DragInt("##height", &height, 1.0f, 1, static_cast<int>(kPlatformImageSideMax), "H %d",
                           ImGuiSliderFlags_AlwaysClamp)) {
            zone.height = static_cast<std::uint32_t>(std::clamp(height, 1, static_cast<int>(kPlatformImageSideMax)));
            if (zone.lockAspectRatio) {
                zone.width = static_cast<std::uint32_t>(
                    std::clamp(static_cast<std::int64_t>(std::llround(static_cast<double>(zone.height) * aspect)),
                               std::int64_t{1}, static_cast<std::int64_t>(kPlatformImageSideMax)));
            }
            canvas.modified = true;
        }
    } else {
        float wUnit = static_cast<float>(ExportZonePxToUnit(zone.width, zone.unit, zone.ppi));
        float hUnit = static_cast<float>(ExportZonePxToUnit(zone.height, zone.unit, zone.ppi));
        const float maxUnit = static_cast<float>(ExportZonePxToUnit(kPlatformImageSideMax, zone.unit, zone.ppi));
        const std::string wFmt = std::format("W %.2f {}", ExportUnitSuffix(zone.unit));
        const std::string hFmt = std::format("H %.2f {}", ExportUnitSuffix(zone.unit));
        ImGui::SetNextItemWidth(halfWidth);
        if (ImGui::DragFloat("##widthUnit", &wUnit, 0.5f, 0.1f, maxUnit, wFmt.c_str(), ImGuiSliderFlags_AlwaysClamp)) {
            zone.width = static_cast<std::uint32_t>(
                std::clamp(static_cast<std::int64_t>(std::llround(ExportZoneUnitToPx(wUnit, zone.unit, zone.ppi))),
                           std::int64_t{1}, static_cast<std::int64_t>(kPlatformImageSideMax)));
            if (zone.lockAspectRatio) {
                zone.height = static_cast<std::uint32_t>(
                    std::clamp(static_cast<std::int64_t>(std::llround(static_cast<double>(zone.width) / aspect)),
                               std::int64_t{1}, static_cast<std::int64_t>(kPlatformImageSideMax)));
            }
            canvas.modified = true;
        }
        ImGui::SameLine(0.0f, spacing);
        ImGui::SetNextItemWidth(halfWidth);
        if (ImGui::DragFloat("##heightUnit", &hUnit, 0.5f, 0.1f, maxUnit, hFmt.c_str(), ImGuiSliderFlags_AlwaysClamp)) {
            zone.height = static_cast<std::uint32_t>(
                std::clamp(static_cast<std::int64_t>(std::llround(ExportZoneUnitToPx(hUnit, zone.unit, zone.ppi))),
                           std::int64_t{1}, static_cast<std::int64_t>(kPlatformImageSideMax)));
            if (zone.lockAspectRatio) {
                zone.width = static_cast<std::uint32_t>(
                    std::clamp(static_cast<std::int64_t>(std::llround(static_cast<double>(zone.height) * aspect)),
                               std::int64_t{1}, static_cast<std::int64_t>(kPlatformImageSideMax)));
            }
            canvas.modified = true;
        }
    }

    if (ImGui::Checkbox(TextLabel(Text::ExportZoneLockAspect), &zone.lockAspectRatio)) {
        canvas.modified = true;
    }
    ImGui::SameLine();
    if (ImGui::SmallButton(TextLabel(Text::ExportZoneSwapOrientation))) {
        std::swap(zone.width, zone.height);
        canvas.modified = true;
    }

    if (zone.unit != ExportZoneUnit::Px || (!zone.bleed.Empty() && zone.includeBleedInExport)) {
        const ExportZoneBounds finalBounds = ExportZoneExportBounds(zone);
        if (finalBounds.width != zone.width || finalBounds.height != zone.height) {
            ImGui::TextDisabled("Trim: %ux%u px  |  Export: %ux%u px", zone.width, zone.height, finalBounds.width,
                                finalBounds.height);
        } else {
            ImGui::TextDisabled("Trim: %ux%u px", zone.width, zone.height);
        }
    }

    // Bleed (outward from trim)
    if (ImGui::CollapsingHeader(TextLabel(Text::ExportZoneBleed))) {
        static bool bleedLinked = true;
        if (ExportZoneInsetsEditor("bleed", zone.bleed, zone.unit, zone.ppi, bleedLinked)) {
            canvas.modified = true;
        }
        if (ImGui::Checkbox(TextLabel(Text::ExportZoneIncludeBleed), &zone.includeBleedInExport)) {
            canvas.modified = true;
        }
    }

    // Inner guides (safe space, inner frame / kihon-waku, etc.)
    if (ImGui::CollapsingHeader(TextLabel(Text::ExportZoneGuides))) {
        if (ImGui::SmallButton(TextLabel(Text::ExportZoneGuideSafeSpace))) {
            const float insetPx = static_cast<float>(ExportZoneUnitToPx(
                zone.unit == ExportZoneUnit::Px ? 40.0 : (zone.unit == ExportZoneUnit::Mm ? 10.0 : 0.4), zone.unit,
                zone.ppi));
            zone.guides.push_back(ExportZoneGuide{
                .name = TextGet(Text::ExportZoneGuideSafeSpace),
                .insets = {.top = insetPx, .right = insetPx, .bottom = insetPx, .left = insetPx},
                .color = {.r = 0.25f, .g = 0.85f, .b = 0.55f, .a = 0.85f},
                .visible = true,
                .dashed = true,
            });
            canvas.modified = true;
        }
        ImGui::SameLine();
        if (ImGui::SmallButton(TextLabel(Text::ExportZoneGuideInnerFrame))) {
            const float insetPx = static_cast<float>(ExportZoneUnitToPx(
                zone.unit == ExportZoneUnit::Px ? 80.0 : (zone.unit == ExportZoneUnit::Mm ? 18.0 : 0.7), zone.unit,
                zone.ppi));
            zone.guides.push_back(ExportZoneGuide{
                .name = TextGet(Text::ExportZoneGuideInnerFrame),
                .insets = {.top = insetPx, .right = insetPx, .bottom = insetPx, .left = insetPx},
                .color = {.r = 0.25f, .g = 0.72f, .b = 0.95f, .a = 0.85f},
                .visible = true,
                .dashed = false,
            });
            canvas.modified = true;
        }

        std::size_t removeGuide = zone.guides.size();
        for (std::size_t i = 0; i < zone.guides.size(); ++i) {
            ExportZoneGuide& g = zone.guides[i];
            ImGui::PushID(static_cast<int>(i));
            ImGui::Separator();
            if (ImGui::Checkbox("##vis", &g.visible)) {
                canvas.modified = true;
            }
            ImGui::SameLine(0.0f, spacing);
            std::array<float, 4> col{g.color.r, g.color.g, g.color.b, g.color.a};
            if (ImGui::ColorEdit4("##col", col.data(),
                                  ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_AlphaBar)) {
                g.color = Color::Srgb{.r = col[0], .g = col[1], .b = col[2], .a = col[3]};
                canvas.modified = true;
            }
            ImGui::SameLine(0.0f, spacing);
            std::array<char, 64> nameBuf{};
            std::copy_n(g.name.begin(), std::min(g.name.size(), nameBuf.size() - 1), nameBuf.begin());
            const float delW = ImGui::CalcTextSize("X").x + (ImGui::GetStyle().FramePadding.x * 2.0f);
            ImGui::SetNextItemWidth(std::max(1.0f, ImGui::GetContentRegionAvail().x - delW - spacing));
            if (ImGui::InputText("##gname", nameBuf.data(), nameBuf.size())) {
                g.name = nameBuf.data();
                canvas.modified = true;
            }
            ImGui::SameLine(0.0f, spacing);
            if (ImGui::SmallButton("X")) {
                removeGuide = i;
            }
            if (ImGui::Checkbox(TextLabel(Text::ExportZoneGuideDashed), &g.dashed)) {
                canvas.modified = true;
            }
            static bool guideLinked = false;
            if (ExportZoneInsetsEditor("ginsets", g.insets, zone.unit, zone.ppi, guideLinked)) {
                canvas.modified = true;
            }
            ImGui::PopID();
        }
        if (removeGuide < zone.guides.size()) {
            zone.guides.erase(zone.guides.begin() + static_cast<std::ptrdiff_t>(removeGuide));
            canvas.modified = true;
        }
    }

    ImGui::TextUnformatted(TextGet(Text::ExportZonePosition));
    std::int64_t x = zone.x;
    std::int64_t y = zone.y;
    ImGui::SetNextItemWidth(halfWidth);
    if (ImGui::DragScalar("##x", ImGuiDataType_S64, &x, 1.0f, nullptr, nullptr, "X %lld")) {
        zone.x = x;
        canvas.modified = true;
    }
    ImGui::SameLine(0.0f, spacing);
    ImGui::SetNextItemWidth(halfWidth);
    if (ImGui::DragScalar("##y", ImGuiDataType_S64, &y, 1.0f, nullptr, nullptr, "Y %lld")) {
        zone.y = y;
        canvas.modified = true;
    }

    ImGui::TextUnformatted(TextGet(Text::ExportZoneOutputPath));
    auto& buf = gUiState.exportZonePath[window];
    const std::string currentUtf8 = PathUtf8(zone.path);
    const bool syncPath = gUiState.exportZonePathId[window] != zone.id
                       || (ImGui::GetActiveID() != ImGui::GetID("##path") && currentUtf8 != buf.data());
    if (syncPath) {
        buf = {};
        std::copy_n(currentUtf8.begin(), std::min(currentUtf8.size(), buf.size() - 1), buf.begin());
        gUiState.exportZonePathId[window] = zone.id;
    }
    const char* browseLabel = TextLabel(Text::ExportZoneBrowse);
    const float browseWidth =
        ImGui::CalcTextSize(TextGet(Text::ExportZoneBrowse)).x + (ImGui::GetStyle().FramePadding.x * 2.0f);
    ImGui::SetNextItemWidth(std::max(1.0f, ImGui::GetContentRegionAvail().x - browseWidth - spacing));
    if (ImGui::InputTextWithHint("##path", TextGet(Text::ExportZoneOutputPathHint), buf.data(), buf.size())) {
        const std::string_view text(buf.data());
        zone.path = std::filesystem::path(std::u8string(text.begin(), text.end()));
        canvas.modified = true;
    }
    ImGui::SameLine(0.0f, spacing);
    if (ImGui::Button(browseLabel)) {
        ActionRequestPush(window, ActionId::ExportZoneBrowse, zone.id);
    }

    if (ImGui::Checkbox(TextLabel(Text::ExportBackground), &zone.background)) {
        canvas.modified = true;
    }

    const Text exportBlocked = ActionBlocked(window, ActionId::ExportZoneExport, zone.id);
    ImGui::BeginDisabled(exportBlocked != Text::Count_);
    if (ImGui::Button(TextLabel(Text::ExportZoneExport))) {
        ActionRequestPush(window, ActionId::ExportZoneExport, zone.id);
    }
    ImGui::EndDisabled();
    if (exportBlocked != Text::Count_ && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("%s", TextGet(exportBlocked));
    }
    ImGui::SameLine();
    if (ImGui::Button(TextLabel(Text::ExportZoneDelete))) {
        ActionRequestPush(window, ActionId::ExportZoneDelete, zone.id);
    }
    ImGui::PopID();
}

// The canvas's export zones: add, select, inspect parameters (resolution and output path), and export one or all
// selected zones.
void ExportZonesWindow(Window window) noexcept {
    ZoneScopedN("ExportZonesWindow");
    if (!ImGui::Begin(TextLabel(Text::ExportZones), &gUiState.exportZonesShown[window])) {
        ImGui::End();
        return;
    }
    CanvasState* canvas = WindowCanvasGet(window);
    if (!canvas) {
        ImGui::TextDisabled("%s", TextGet(Text::NoCanvas));
        ImGui::End();
        return;
    }
    if (ImGui::Button(TextLabel(Text::ExportZoneNew))) {
        AppExportZoneNew(window, false);
    }
    if (canvas->selection != kLayerInvalid && !SelectionEmpty(canvas->selectionBounds)) {
        ImGui::SameLine();
        if (ImGui::Button(TextLabel(Text::ExportZoneFromSelection))) {
            AppExportZoneNew(window, true);
        }
    }
    ImGui::SameLine();
    const Text exportSelectedBlocked = ActionBlocked(window, ActionId::ExportZoneExportSelected, 0);
    ImGui::BeginDisabled(exportSelectedBlocked != Text::Count_);
    if (ImGui::Button(TextLabel(Text::ExportZoneExportSelected))) {
        ActionRequestPush(window, ActionId::ExportZoneExportSelected);
    }
    ImGui::EndDisabled();
    if (exportSelectedBlocked != Text::Count_ && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("%s", TextGet(exportSelectedBlocked));
    }
    ImGui::Checkbox(TextLabel(Text::ExportZoneFramesShown), &gUiState.preferences.exportZoneFramesShown);
    ImGui::SetItemTooltip("%s", TextGet(Text::ExportZoneFramesShownTip));
    ImGui::Checkbox(TextLabel(Text::ExportZoneGuidesShown), &gUiState.preferences.exportZoneGuidesShown);
    ImGui::Separator();

    if (canvas->exportZones.empty()) {
        ImGui::TextDisabled("%s", TextGet(Text::NoExportZones));
    }
    int selectedCount = 0;
    ExportZone* onlySelected = nullptr;
    const float exportWidth =
        ImGui::CalcTextSize(TextGet(Text::ExportZoneExport)).x + (ImGui::GetStyle().FramePadding.x * 2.0f);
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    for (ExportZone& zone : canvas->exportZones) {
        ImGui::PushID(static_cast<int>(zone.id));
        ImGui::Checkbox("##sel", &zone.selected);
        ImGui::SameLine();
        const std::string label = std::format("{}  {}", ExportZoneLabel(zone), ExportZoneDimensionSummary(zone));
        const float rowWidth = std::max(1.0f, ImGui::GetContentRegionAvail().x - exportWidth - spacing);
        const bool clicked =
            ImGui::Selectable(label.c_str(), zone.selected, ImGuiSelectableFlags_AllowDoubleClick, ImVec2(rowWidth, 0));
        if (ImGui::BeginPopupContextItem("##zoneMenu")) {
            MenuAction(window, Text::ExportZoneExport, ActionId::ExportZoneExport, false, zone.id);
            MenuAction(window, Text::ExportZoneFocus, ActionId::ExportZoneFocus, false, zone.id);
            MenuAction(window, Text::ExportZoneDuplicate, ActionId::ExportZoneDuplicate, false, zone.id);
            MenuAction(window, Text::ExportZoneDelete, ActionId::ExportZoneDelete, false, zone.id);
            ImGui::EndPopup();
        }
        if (clicked) {
            if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                ActionRequestPush(window, ActionId::ExportZoneFocus, zone.id);
            } else if (ImGui::GetIO().KeyCtrl) {
                zone.selected = !zone.selected;
            } else {
                for (ExportZone& other : canvas->exportZones) {
                    other.selected = other.id == zone.id;
                }
            }
        }
        ImGui::SameLine();
        const Text rowExportBlocked = ActionBlocked(window, ActionId::ExportZoneExport, zone.id);
        ImGui::BeginDisabled(rowExportBlocked != Text::Count_);
        if (ImGui::Button(TextLabel(Text::ExportZoneExport))) {
            ActionRequestPush(window, ActionId::ExportZoneExport, zone.id);
        }
        ImGui::EndDisabled();
        if (rowExportBlocked != Text::Count_ && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("%s", TextGet(rowExportBlocked));
        }
        ImGui::PopID();
    }
    for (ExportZone& zone : canvas->exportZones) {
        if (zone.selected) {
            ++selectedCount;
            onlySelected = &zone;
        }
    }
    if (selectedCount == 1 && onlySelected) {
        ImGui::Separator();
        ExportZoneInspector(window, *canvas, *onlySelected);
    } else if (selectedCount > 1) {
        ImGui::Separator();
        ImGui::TextDisabled(TextGet(Text::ExportZoneSelectedCount), selectedCount);
    }
    ImGui::End();
}

// The current color slot's picker, every slot, and the colors painted with lately.
void ColorWindow(Window window, ToolsState& tools) noexcept {
    ZoneScopedN("ColorWindow");
    if (!ImGui::Begin(TextLabel(Text::Color), &gUiState.colorShown[window])) {
        ImGui::End();
        return;
    }
    const auto imColor = [](const Color::Srgb& color) {
        return ImVec4(color.r, color.g, color.b, color.a);
    };
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::ColorPicker4("##picker", &tools.colors[tools.colorSlot].r, ImGuiColorEditFlags_AlphaBar);
    ImGui::SeparatorText(TextGet(Text::ColorSlots));
    const float size = ImGui::GetFrameHeight();
    const ImU32 accent = ImGui::GetColorU32(ImGuiCol_CheckMark);
    std::size_t removed = tools.colors.size();
    for (std::size_t i = 0; i < tools.colors.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        if (i != 0) {
            ImGui::SameLine();
        }
        if (ImGui::ColorButton("##slot", imColor(tools.colors[i]),
                               ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_AlphaPreviewHalf,
                               ImVec2(size, size))) {
            tools.colorSlot = static_cast<std::uint32_t>(i);
        }
        ImGui::SetItemTooltip("%s", TextGet(Text::ColorSlotTip));
        if (i == tools.colorSlot) {
            const ImVec2 min = ImGui::GetItemRectMin();
            const ImVec2 max = ImGui::GetItemRectMax();
            ImGui::GetWindowDrawList()->AddRect(ImVec2(min.x - 2.0f, min.y - 2.0f), ImVec2(max.x + 2.0f, max.y + 2.0f),
                                                accent, 0.0f, 1.0f);
        }
        if (ImGui::BeginPopupContextItem("##slotMenu")) {
            ImGui::BeginDisabled(tools.colors.size() <= kColorSlotsMin);
            if (ImGui::MenuItem(TextLabel(Text::ColorSlotRemove))) {
                removed = i;
            }
            ImGui::EndDisabled();
            ImGui::EndPopup();
        }
        ImGui::PopID();
    }
    if (removed < tools.colors.size()) {
        tools.colors.erase(tools.colors.begin() + static_cast<std::ptrdiff_t>(removed));
        if (tools.colorSlot > removed || tools.colorSlot == tools.colors.size()) {
            --tools.colorSlot;
        }
    }
    if (tools.colors.size() < kColorSlotsMax) {
        ImGui::SameLine();
        if (ImGui::Button("+", ImVec2(size, size))) {
            tools.colors.push_back(tools.colors[tools.colorSlot]);
        }
        ImGui::SetItemTooltip("%s", TextGet(Text::ColorSlotAddTip));
    }
    ImGui::SeparatorText(TextGet(Text::RecentColors));
    if (tools.recentColors.empty()) {
        ImGui::TextDisabled("%s", TextGet(Text::NoRecentColors));
    }
    for (std::size_t i = 0; i < tools.recentColors.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        if (i % 8 != 0) {
            ImGui::SameLine();
        }
        if (ImGui::ColorButton("##recent", imColor(tools.recentColors[i]), ImGuiColorEditFlags_AlphaPreviewHalf,
                               ImVec2(size, size))) {
            tools.colors[tools.colorSlot] = tools.recentColors[i];
        }
        ImGui::PopID();
    }
    ImGui::End();
}

void ToolWindow(Window window, ToolsState& tools) noexcept {
    ZoneScopedN("ToolWindow");
    if (ImGui::Begin(TextLabel(Text::Tool), &gUiState.toolShown[window])) {
        ToolState& tool = ToolCurrent(tools);
        ImGui::TextUnformatted(tool.name.data());
        if (ImGui::RadioButton(TextLabel(Text::Layer), tool.target == ToolTarget::Layer)) {
            tool.target = ToolTarget::Layer;
        }
        ImGui::SameLine();
        if (ImGui::RadioButton(TextLabel(Text::Selection), tool.target == ToolTarget::Selection)) {
            tool.target = ToolTarget::Selection;
            if (tool.shape == ToolShape::Path) {
                tool.shape = ToolShape::Box;
            }
        }
        ImGui::SameLine();
        if (ImGui::RadioButton(TextLabel(Text::Tags), tool.target == ToolTarget::Tags)) {
            tool.target = ToolTarget::Tags;
        }
        ImGui::SameLine();
        if (ImGui::RadioButton(TextLabel(Text::TargetColor), tool.target == ToolTarget::Color)) {
            tool.target = ToolTarget::Color;
        }
        if (ImGui::RadioButton(TextLabel(Text::TargetExportZone), tool.target == ToolTarget::ExportZone)) {
            tool.target = ToolTarget::ExportZone;
        }
        ImGui::SameLine();
        if (ImGui::RadioButton(TextLabel(Text::TargetRuler), tool.target == ToolTarget::Ruler)) {
            tool.target = ToolTarget::Ruler;
        }
        ImGui::SameLine();
        if (ImGui::RadioButton(TextLabel(Text::TargetLiquify), tool.target == ToolTarget::Liquify)) {
            tool.target = ToolTarget::Liquify;
        }
        ImGui::Separator();
        if (tool.target == ToolTarget::Liquify) {
            constexpr std::array<Text, std::to_underlying(LiquifyMode::Count_)> kLiquifyModeTexts = {
                Text::LiquifyModePush,
                Text::LiquifyModeBloat,
                Text::LiquifyModePinch,
                Text::LiquifyModeTwirlCw,
                Text::LiquifyModeTwirlCcw,
            };
            if (ImGui::BeginCombo(TextLabel(Text::LiquifyModeLabel),
                                  TextGet(kLiquifyModeTexts[std::to_underlying(tool.liquifyMode)]))) {
                for (std::size_t i = 0; i < kLiquifyModeTexts.size(); ++i) {
                    const auto mode = static_cast<LiquifyMode>(i);
                    if (ImGui::Selectable(TextLabel(kLiquifyModeTexts[i]), tool.liquifyMode == mode)) {
                        tool.liquifyMode = mode;
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::SliderFloat(TextLabel(Text::LiquifySize), &tool.liquifyRadius, kLiquifyRadiusMin, kLiquifyRadiusMax,
                               "%.0f px", ImGuiSliderFlags_AlwaysClamp);
            float strengthPct = tool.liquifyStrength * 100.0f;
            if (ImGui::SliderFloat(TextLabel(Text::LiquifyStrength), &strengthPct, 5.0f, 100.0f, "%.0f%%",
                                   ImGuiSliderFlags_AlwaysClamp)) {
                tool.liquifyStrength = strengthPct * 0.01f;
            }
            float hardnessPct = tool.liquifyHardness * 100.0f;
            if (ImGui::SliderFloat(TextLabel(Text::LiquifyHardness), &hardnessPct, 0.0f, 100.0f, "%.0f%%",
                                   ImGuiSliderFlags_AlwaysClamp)) {
                tool.liquifyHardness = hardnessPct * 0.01f;
            }
        } else if (tool.target == ToolTarget::Ruler) {
            constexpr std::array<Text, std::to_underlying(RulerKind::Count_)> kRulerKindTexts = {
                Text::RulerKindLine,
                Text::RulerKindSymmetryAxial,
                Text::RulerKindSymmetryRadial,
                Text::RulerKindPerspective,
            };
            constexpr std::array<Text, std::to_underlying(PerspectiveMode::Count_)> kPerspectiveModeTexts = {
                Text::RulerPerspectiveMode1P,
                Text::RulerPerspectiveMode2P,
                Text::RulerPerspectiveMode3P,
            };
            constexpr std::array<Text, kPerspectiveAxesMax + 1> kPerspectiveAxisTexts = {
                Text::RulerPerspectiveAxisAuto,
                Text::RulerPerspectiveAxisVp1,
                Text::RulerPerspectiveAxisVp2,
                Text::RulerPerspectiveAxisVp3,
            };
            const auto kindNames = TextsGet(kRulerKindTexts);
            int kind = std::to_underlying(tool.rulerKind);
            if (ImGui::Combo(TextLabel(Text::RulerKindLabel), &kind, kindNames.data(),
                             static_cast<int>(kindNames.size()))) {
                tool.rulerKind = static_cast<RulerKind>(kind);
            }
            if (tool.rulerKind == RulerKind::SymmetryRadial) {
                int count = static_cast<int>(tool.radialCount);
                if (ImGui::SliderInt(TextLabel(Text::RulerRadialCount), &count,
                                     static_cast<int>(kRadialSymmetryMin), static_cast<int>(kRadialSymmetryMax), "%d",
                                     ImGuiSliderFlags_AlwaysClamp)) {
                    tool.radialCount = static_cast<std::uint32_t>(count);
                }
            } else if (tool.rulerKind == RulerKind::Perspective) {
                const auto modeNames = TextsGet(kPerspectiveModeTexts);
                int mode = std::to_underlying(tool.perspectiveMode);
                if (ImGui::Combo(TextLabel(Text::RulerPerspectiveMode), &mode, modeNames.data(),
                                 static_cast<int>(modeNames.size()))) {
                    tool.perspectiveMode = static_cast<PerspectiveMode>(mode);
                }
                ImGui::SliderFloat(TextLabel(Text::RulerPerspectiveFov), &tool.perspectiveFov,
                                   static_cast<float>(kPerspectiveFovMin), static_cast<float>(kPerspectiveFovMax),
                                   "%.0f\xC2\xB0", ImGuiSliderFlags_AlwaysClamp);
                if (tool.perspectiveMode == PerspectiveMode::ThreePoint) {
                    ImGui::SliderFloat(TextLabel(Text::RulerPerspectivePitch), &tool.perspectivePitch,
                                       static_cast<float>(kPerspectivePitchMin),
                                       static_cast<float>(kPerspectivePitchMax), "%.1f\xC2\xB0",
                                       ImGuiSliderFlags_AlwaysClamp);
                } else {
                    float horizonPct = tool.perspectiveHorizon * 100.0f;
                    if (ImGui::SliderFloat(TextLabel(Text::RulerPerspectiveHorizon), &horizonPct, -50.0f, 50.0f,
                                           "%.0f%%", ImGuiSliderFlags_AlwaysClamp)) {
                        tool.perspectiveHorizon = horizonPct * 0.01f;
                    }
                }
                ImGui::SliderFloat(TextLabel(Text::RulerPerspectiveRoll), &tool.perspectiveRoll,
                                   static_cast<float>(kPerspectiveRollMin), static_cast<float>(kPerspectiveRollMax),
                                   "%.1f\xC2\xB0", ImGuiSliderFlags_AlwaysClamp);
                ImGui::SliderFloat(TextLabel(Text::RulerPerspectiveYaw), &tool.perspectiveYaw,
                                   static_cast<float>(kPerspectiveYawMin), static_cast<float>(kPerspectiveYawMax),
                                   "%.1f\xC2\xB0", ImGuiSliderFlags_AlwaysClamp);
                float fisheyePct = tool.perspectiveFisheye * 100.0f;
                if (ImGui::SliderFloat(TextLabel(Text::RulerPerspectiveFisheye), &fisheyePct, 0.0f, 100.0f, "%.0f%%",
                                       ImGuiSliderFlags_AlwaysClamp)) {
                    tool.perspectiveFisheye = fisheyePct * 0.01f;
                }
                const char* createGridFmt = tool.perspectiveGridDensity <= 0.01f ? "Off" : "%.1fx";
                ImGui::SliderFloat(TextLabel(Text::RulerPerspectiveGrid), &tool.perspectiveGridDensity,
                                   static_cast<float>(kPerspectiveGridDensityMin),
                                   static_cast<float>(kPerspectiveGridDensityMax), createGridFmt,
                                   ImGuiSliderFlags_AlwaysClamp);
                if (WindowCanvasGet(window) && ImGui::Button(TextLabel(Text::RulerPerspectiveCreate))) {
                    AppRulerPerspectiveCreate(window);
                }
            }
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextDisabled("%s", TextGet(Text::RulerToolTip));
            ImGui::PopTextWrapPos();
            if (CanvasState* canvas = WindowCanvasGet(window)) {
                ImGui::Checkbox(TextLabel(Text::RulerSnap), &canvas->rulerSnap);
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
                    ImGui::SetTooltip("%s", TextGet(Text::RulerSnapTip));
                }
                ImGui::SameLine();
                ImGui::Checkbox(TextLabel(Text::RulerSymmetry), &canvas->symmetryEnabled);
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
                    ImGui::SetTooltip("%s", TextGet(Text::RulerSymmetryTip));
                }
                if (!canvas->rulers.empty()) {
                    if (ImGui::Button(TextLabel(Text::RulerClear))) {
                        ActionRequestPush(window, ActionId::RulerClear);
                    }
                }
                ImGui::Separator();
                if (canvas->rulers.empty()) {
                    ImGui::TextDisabled("%s", TextGet(Text::NoRulers));
                } else {
                    std::uint32_t deleteId = 0;
                    for (std::size_t i = 0; i < canvas->rulers.size(); ++i) {
                        Ruler& ruler = canvas->rulers[i];
                        const bool isSym = RulerIsSymmetry(ruler.kind);
                        ImGui::PushID(static_cast<int>(ruler.id));
                        if (ImGui::Checkbox("##enabled", &ruler.enabled)) {
                            std::vector<Ruler> before = canvas->rulers;
                            before[i].enabled = !ruler.enabled;
                            if (isSym) {
                                before[i].selected = !ruler.enabled;
                                ruler.selected = ruler.enabled;
                            } else if (ruler.kind == RulerKind::Perspective && ruler.enabled) {
                                for (Ruler& other : canvas->rulers) {
                                    if (other.kind == RulerKind::Perspective && other.id != ruler.id) {
                                        other.enabled = false;
                                        other.selected = false;
                                    }
                                }
                                ruler.selected = true;
                            }
                            AppRulerHistoryPush(*canvas, std::move(before));
                            canvas->modified = true;
                        }
                        ImGui::SameLine();
                        char nameBuf[64]{};
                        std::string rowLabel;
                        if (ruler.kind == RulerKind::SymmetryRadial) {
                            std::snprintf(nameBuf, sizeof(nameBuf), TextGet(Text::RulerRadialName), ruler.id);
                            rowLabel = std::format("{}  ({}x)", nameBuf, ruler.radial.count);
                        } else if (ruler.kind == RulerKind::SymmetryAxial) {
                            std::snprintf(nameBuf, sizeof(nameBuf), TextGet(Text::RulerAxialName), ruler.id);
                            rowLabel = std::format("{}  ({:.1f} deg)", nameBuf, RulerLineAngleDegrees(ruler.line));
                        } else if (ruler.kind == RulerKind::Perspective) {
                            std::snprintf(nameBuf, sizeof(nameBuf), TextGet(Text::RulerPerspectiveName), ruler.id);
                            const char* modeTag = ruler.perspective.mode == PerspectiveMode::OnePoint   ? "1P"
                                                : ruler.perspective.mode == PerspectiveMode::TwoPoint   ? "2P"
                                                                                                        : "3P";
                            const char* axisTag =
                                TextGet(kPerspectiveAxisTexts[std::min<std::size_t>(ruler.perspective.selectedAxis,
                                                                                    kPerspectiveAxesMax)]);
                            rowLabel = std::format("{}  ({} / {})", nameBuf, modeTag, axisTag);
                        } else {
                            std::snprintf(nameBuf, sizeof(nameBuf), TextGet(Text::RulerLineName), ruler.id);
                            rowLabel = std::format("{}  ({:.1f} deg)", nameBuf, RulerLineAngleDegrees(ruler.line));
                        }
                        const float deleteWidth =
                            ImGui::CalcTextSize("X").x + (ImGui::GetStyle().FramePadding.x * 2.0f);
                        const float selectableWidth =
                            std::max(1.0f, ImGui::GetContentRegionAvail().x - deleteWidth - ImGui::GetStyle().ItemSpacing.x);
                        if (ImGui::Selectable(rowLabel.c_str(), ruler.selected, ImGuiSelectableFlags_None,
                                              ImVec2(selectableWidth, 0.0f))) {
                            const bool isPersp = ruler.kind == RulerKind::Perspective;
                            if (ImGui::GetIO().KeyCtrl) {
                                ruler.selected = !ruler.selected;
                                if (isSym) {
                                    ruler.enabled = ruler.selected;
                                    canvas->modified = true;
                                } else if (isPersp && ruler.selected) {
                                    for (Ruler& other : canvas->rulers) {
                                        if (other.kind == RulerKind::Perspective) {
                                            other.enabled = other.id == ruler.id;
                                        }
                                    }
                                    canvas->modified = true;
                                }
                            } else {
                                for (Ruler& other : canvas->rulers) {
                                    if (RulerIsSymmetry(other.kind) == isSym) {
                                        other.selected = other.id == ruler.id;
                                        if (isSym) {
                                            other.enabled = other.selected;
                                        } else if (isPersp && other.kind == RulerKind::Perspective) {
                                            other.enabled = other.id == ruler.id;
                                        }
                                    }
                                }
                                if (isSym || isPersp) {
                                    canvas->modified = true;
                                }
                            }
                        }
                        ImGui::SameLine();
                        if (ImGui::SmallButton("X")) {
                            deleteId = ruler.id;
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
                            ImGui::SetTooltip("%s", TextGet(Text::RulerDelete));
                        }
                        ImGui::PopID();
                    }
                    if (deleteId != 0) {
                        ActionRequestPush(window, ActionId::RulerDelete, deleteId);
                    }
                    Ruler* onlySelected = nullptr;
                    int selectedCount = 0;
                    for (Ruler& ruler : canvas->rulers) {
                        if (ruler.selected) {
                            ++selectedCount;
                            onlySelected = &ruler;
                        }
                    }
                    if (selectedCount == 1 && onlySelected) {
                        ImGui::Separator();
                        static std::vector<Ruler> sRulerEditSnapshot;
                        const auto trackContinuousUndo = [&]() {
                            if (ImGui::IsItemActivated()) {
                                sRulerEditSnapshot = canvas->rulers;
                            }
                            if (ImGui::IsItemDeactivatedAfterEdit() && !sRulerEditSnapshot.empty()) {
                                AppRulerHistoryPush(*canvas, std::move(sRulerEditSnapshot));
                                sRulerEditSnapshot.clear();
                            }
                        };
                        const auto editRulerColor = [&](const char* label, RulerColor& target,
                                                        RulerColor fallback) -> bool {
                            const RulerColor cur = target.a != 0 ? target : fallback;
                            float rgb[3] = {
                                static_cast<float>(cur.r) / 255.0f,
                                static_cast<float>(cur.g) / 255.0f,
                                static_cast<float>(cur.b) / 255.0f,
                            };
                            const bool edited = ImGui::ColorEdit3(label, rgb, ImGuiColorEditFlags_NoInputs);
                            trackContinuousUndo();
                            if (edited) {
                                target = RulerColor{
                                    .r = static_cast<std::uint8_t>(std::round(std::clamp(rgb[0], 0.0f, 1.0f) * 255.0f)),
                                    .g = static_cast<std::uint8_t>(std::round(std::clamp(rgb[1], 0.0f, 1.0f) * 255.0f)),
                                    .b = static_cast<std::uint8_t>(std::round(std::clamp(rgb[2], 0.0f, 1.0f) * 255.0f)),
                                    .a = 255,
                                };
                                canvas->modified = true;
                            }
                            return edited;
                        };
                        if (onlySelected->kind == RulerKind::SymmetryRadial) {
                            editRulerColor(TextLabel(Text::RulerColor), onlySelected->color,
                                           kRulerColorSymmetryDefault);
                            int count = static_cast<int>(onlySelected->radial.count);
                            const bool countEdited = ImGui::SliderInt(
                                TextLabel(Text::RulerRadialCount), &count, static_cast<int>(kRadialSymmetryMin),
                                static_cast<int>(kRadialSymmetryMax), "%d", ImGuiSliderFlags_AlwaysClamp);
                            trackContinuousUndo();
                            if (countEdited) {
                                onlySelected->radial.count = static_cast<std::uint32_t>(count);
                                canvas->modified = true;
                            }
                            auto angleDeg =
                                static_cast<float>(onlySelected->radial.angle * (180.0 / std::numbers::pi));
                            const bool angleEdited = ImGui::DragFloat(TextLabel(Text::RulerAngle), &angleDeg, 0.5f,
                                                                      -180.0f, 180.0f, "%.1f\xC2\xB0");
                            trackContinuousUndo();
                            if (angleEdited) {
                                onlySelected->radial.angle =
                                    static_cast<double>(angleDeg) * (std::numbers::pi / 180.0);
                                canvas->modified = true;
                            }
                        } else if (onlySelected->kind == RulerKind::Perspective) {
                            PerspectiveRuler& rig = onlySelected->perspective;
                            editRulerColor(TextLabel(Text::RulerColor), onlySelected->color, kRulerColorLineDefault);
                            const auto axisNames = TextsGet(kPerspectiveAxisTexts);
                            int activeAxis = static_cast<int>(rig.selectedAxis);
                            if (ImGui::Combo(TextLabel(Text::RulerPerspectiveAxis), &activeAxis, axisNames.data(),
                                             static_cast<int>(axisNames.size()))) {
                                rig.selectedAxis = static_cast<std::uint8_t>(activeAxis);
                            }
                            for (std::uint8_t a = 0; a < kPerspectiveAxesMax; ++a) {
                                if (a > 0) {
                                    ImGui::SameLine();
                                }
                                ImGui::PushID(a);
                                const std::vector<Ruler> preToggle = canvas->rulers;
                                if (ImGui::Checkbox(TextGet(kPerspectiveAxisTexts[a + 1]), &rig.axes[a].enabled)) {
                                    AppRulerHistoryPush(*canvas, preToggle);
                                    if (!rig.axes[a].enabled && rig.selectedAxis == a + 1) {
                                        rig.selectedAxis = 0;
                                    }
                                    canvas->modified = true;
                                }
                                ImGui::SameLine(0.0f, 4.0f);
                                editRulerColor("##axisColor", rig.axes[a].color, PerspectiveAxisDefaultColor(a));
                                ImGui::PopID();
                            }
                            const auto modeNames = TextsGet(kPerspectiveModeTexts);
                            int mode = std::to_underlying(rig.mode);
                            bool rebuild = false;
                            const std::vector<Ruler> preMode = canvas->rulers;
                            if (ImGui::Combo(TextGet(Text::RulerPerspectiveMode), &mode, modeNames.data(),
                                             static_cast<int>(modeNames.size()))) {
                                AppRulerHistoryPush(*canvas, preMode);
                                rig.mode = static_cast<PerspectiveMode>(mode);
                                rebuild = true;
                            }
                            auto fov = static_cast<float>(rig.fovDegrees);
                            const bool fovEdited = ImGui::SliderFloat(
                                TextGet(Text::RulerPerspectiveFov), &fov, static_cast<float>(kPerspectiveFovMin),
                                static_cast<float>(kPerspectiveFovMax), "%.0f\xC2\xB0", ImGuiSliderFlags_AlwaysClamp);
                            trackContinuousUndo();
                            if (fovEdited) {
                                rig.fovDegrees = static_cast<double>(fov);
                                rebuild = true;
                            }
                            if (rig.mode == PerspectiveMode::ThreePoint) {
                                auto pitch = static_cast<float>(rig.pitchDegrees);
                                const bool pitchEdited = ImGui::SliderFloat(
                                    TextGet(Text::RulerPerspectivePitch), &pitch,
                                    static_cast<float>(kPerspectivePitchMin), static_cast<float>(kPerspectivePitchMax),
                                    "%.1f\xC2\xB0", ImGuiSliderFlags_AlwaysClamp);
                                trackContinuousUndo();
                                if (pitchEdited) {
                                    rig.pitchDegrees = static_cast<double>(pitch);
                                    rebuild = true;
                                }
                            } else {
                                auto horizonPct = static_cast<float>(rig.horizonOffset * 100.0);
                                const bool horizonEdited =
                                    ImGui::SliderFloat(TextGet(Text::RulerPerspectiveHorizon), &horizonPct, -50.0f,
                                                       50.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp);
                                trackContinuousUndo();
                                if (horizonEdited) {
                                    rig.horizonOffset = static_cast<double>(horizonPct) * 0.01;
                                    rebuild = true;
                                }
                            }
                            auto roll = static_cast<float>(rig.rollDegrees);
                            const bool rollEdited = ImGui::SliderFloat(
                                TextGet(Text::RulerPerspectiveRoll), &roll, static_cast<float>(kPerspectiveRollMin),
                                static_cast<float>(kPerspectiveRollMax), "%.1f\xC2\xB0", ImGuiSliderFlags_AlwaysClamp);
                            trackContinuousUndo();
                            if (rollEdited) {
                                rig.rollDegrees = static_cast<double>(roll);
                                rebuild = true;
                            }
                            auto yaw = static_cast<float>(rig.yawDegrees);
                            const bool yawEdited = ImGui::SliderFloat(
                                TextGet(Text::RulerPerspectiveYaw), &yaw, static_cast<float>(kPerspectiveYawMin),
                                static_cast<float>(kPerspectiveYawMax), "%.1f\xC2\xB0", ImGuiSliderFlags_AlwaysClamp);
                            trackContinuousUndo();
                            if (yawEdited) {
                                rig.yawDegrees = static_cast<double>(yaw);
                                rebuild = true;
                            }
                            auto fisheyePct = static_cast<float>(rig.fisheye * 100.0);
                            const bool fisheyeEdited =
                                ImGui::SliderFloat(TextLabel(Text::RulerPerspectiveFisheye), &fisheyePct, 0.0f, 100.0f,
                                                   "%.0f%%", ImGuiSliderFlags_AlwaysClamp);
                            trackContinuousUndo();
                            if (fisheyeEdited) {
                                rig.fisheye = static_cast<double>(fisheyePct) * 0.01;
                                rebuild = true;
                            }
                            auto gridDensity = static_cast<float>(rig.gridDensity);
                            const char* gridFmt = gridDensity <= 0.01f ? "Off" : "%.1fx";
                            const bool gridEdited = ImGui::SliderFloat(
                                TextLabel(Text::RulerPerspectiveGrid), &gridDensity,
                                static_cast<float>(kPerspectiveGridDensityMin),
                                static_cast<float>(kPerspectiveGridDensityMax), gridFmt, ImGuiSliderFlags_AlwaysClamp);
                            trackContinuousUndo();
                            if (gridEdited) {
                                rig.gridDensity = static_cast<double>(gridDensity);
                                canvas->modified = true;
                            }
                            if (rebuild) {
                                PerspectiveRigRebuild(rig);
                                canvas->modified = true;
                            }
                        } else {
                            editRulerColor(TextLabel(Text::RulerColor), onlySelected->color,
                                           RulerDefaultColor(onlySelected->kind));
                            auto angleDeg = static_cast<float>(RulerLineAngleDegrees(onlySelected->line));
                            const bool angleEdited = ImGui::DragFloat(TextLabel(Text::RulerAngle), &angleDeg, 0.5f,
                                                                      -180.0f, 180.0f, "%.1f\xC2\xB0");
                            trackContinuousUndo();
                            if (angleEdited) {
                                const double rad = static_cast<double>(angleDeg) * (std::numbers::pi / 180.0);
                                const double midX = (onlySelected->line.ax + onlySelected->line.bx) * 0.5;
                                const double midY = (onlySelected->line.ay + onlySelected->line.by) * 0.5;
                                const double halfLen =
                                    std::max(std::hypot(onlySelected->line.bx - onlySelected->line.ax,
                                                        onlySelected->line.by - onlySelected->line.ay)
                                                 * 0.5,
                                             1.0);
                                onlySelected->line.ax = midX - (std::cos(rad) * halfLen);
                                onlySelected->line.ay = midY - (std::sin(rad) * halfLen);
                                onlySelected->line.bx = midX + (std::cos(rad) * halfLen);
                                onlySelected->line.by = midY + (std::sin(rad) * halfLen);
                                canvas->modified = true;
                            }
                        }
                    }
                }
            } else {
                ImGui::TextDisabled("%s", TextGet(Text::NoCanvas));
            }
        } else if (tool.target == ToolTarget::ExportZone) {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextDisabled("%s", TextGet(Text::ExportZoneToolTip));
            ImGui::PopTextWrapPos();
            if (CanvasState* canvas = WindowCanvasGet(window)) {
                if (ImGui::Button(TextLabel(Text::ExportZoneNew))) {
                    AppExportZoneNew(window, false);
                }
                if (canvas->selection != kLayerInvalid && !SelectionEmpty(canvas->selectionBounds)) {
                    ImGui::SameLine();
                    if (ImGui::Button(TextLabel(Text::ExportZoneFromSelection))) {
                        AppExportZoneNew(window, true);
                    }
                }
                const Text exportSelectedBlocked = ActionBlocked(window, ActionId::ExportZoneExportSelected, 0);
                ImGui::BeginDisabled(exportSelectedBlocked != Text::Count_);
                if (ImGui::Button(TextLabel(Text::ExportZoneExportSelected))) {
                    ActionRequestPush(window, ActionId::ExportZoneExportSelected);
                }
                ImGui::EndDisabled();
                if (exportSelectedBlocked != Text::Count_
                    && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    ImGui::SetTooltip("%s", TextGet(exportSelectedBlocked));
                }
                int selectedCount = 0;
                ExportZone* onlySelected = nullptr;
                for (ExportZone& zone : canvas->exportZones) {
                    if (zone.selected) {
                        ++selectedCount;
                        onlySelected = &zone;
                    }
                }
                if (selectedCount == 1 && onlySelected) {
                    ImGui::Separator();
                    ExportZoneInspector(window, *canvas, *onlySelected);
                } else if (selectedCount > 1) {
                    ImGui::Separator();
                    ImGui::TextDisabled(TextGet(Text::ExportZoneSelectedCount), selectedCount);
                }
            } else {
                ImGui::TextDisabled("%s", TextGet(Text::NoCanvas));
            }
        } else if (tool.target == ToolTarget::Color) {
            ImGui::ColorEdit4(TextLabel(Text::Color), &tools.colors[tools.colorSlot].r);
            const auto sourceNames = TextsGet(kEyedropperSourceTexts);
            int source = std::to_underlying(tools.eyedropperSource);
            if (ImGui::Combo(TextLabel(Text::EyedropperSource), &source, sourceNames.data(),
                             static_cast<int>(sourceNames.size()))) {
                tools.eyedropperSource = static_cast<EyedropperSource>(source);
            }
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextDisabled("%s", TextGet(Text::EyedropperTip));
            ImGui::PopTextWrapPos();
        } else if (tool.target == ToolTarget::Layer) {
            if (CanvasState* canvas = WindowCanvasGet(window)) {
                ImGui::Checkbox(TextLabel(Text::RulerSnap), &canvas->rulerSnap);
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
                    ImGui::SetTooltip("%s", TextGet(Text::RulerSnapTip));
                }
                ImGui::SameLine();
                ImGui::Checkbox(TextLabel(Text::RulerSymmetry), &canvas->symmetryEnabled);
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
                    ImGui::SetTooltip("%s", TextGet(Text::RulerSymmetryTip));
                }
                if (Ruler* persp = AppActivePerspectiveRuler(*canvas)) {
                    constexpr std::array<Text, kPerspectiveAxesMax + 1> kAxisTexts = {
                        Text::RulerPerspectiveAxisAuto,
                        Text::RulerPerspectiveAxisVp1,
                        Text::RulerPerspectiveAxisVp2,
                        Text::RulerPerspectiveAxisVp3,
                    };
                    const auto axisNames = TextsGet(kAxisTexts);
                    int activeAxis = static_cast<int>(persp->perspective.selectedAxis);
                    if (ImGui::Combo(TextLabel(Text::RulerPerspectiveAxis), &activeAxis, axisNames.data(),
                                     static_cast<int>(axisNames.size()))) {
                        persp->perspective.selectedAxis = static_cast<std::uint8_t>(activeAxis);
                    }
                }
                ImGui::Separator();
            }
            const auto shapeNames = TextsGet(kShapeTexts);
            int shape = std::to_underlying(tool.shape);
            if (ImGui::Combo(TextLabel(Text::Shape), &shape, shapeNames.data(), static_cast<int>(shapeNames.size()))) {
                tool.shape = static_cast<ToolShape>(shape);
            }
            ImGui::ColorEdit4(TextLabel(Text::Color), &tools.colors[tools.colorSlot].r);
            int blendMode = std::to_underlying(tool.blendMode);
            const auto blendModeNames = TextsGet(kBlendModeTexts);
            if (ImGui::Combo(TextLabel(Text::Blend), &blendMode, blendModeNames.data(),
                             static_cast<int>(blendModeNames.size()))) {
                tool.blendMode = static_cast<BlendMode>(blendMode);
            }
            if (tool.shape == ToolShape::Path) {
                ImGui::SliderFloat(TextLabel(Text::Smoothing), &tool.smoothing, 0.0f, kToolSmoothingMax, "%.1f",
                                   ImGuiSliderFlags_AlwaysClamp);
                ImGui::SetItemTooltip("%s", TextGet(Text::SmoothingTip));
                ImGui::BeginDisabled(tool.smoothing <= 0.0f);
                ImGui::SliderFloat(TextLabel(Text::SmoothingTail), &tool.smoothingTail, 0.0f, 1.0f, "%.2f",
                                   ImGuiSliderFlags_AlwaysClamp);
                ImGui::SetItemTooltip("%s", TextGet(Text::SmoothingTailTip));
                ImGui::EndDisabled();
            }
            BrushSourceEdit(window, tools.shaders[tool.shader]);
            BrushEdit(window, tool.brush, tools.shaders[tool.shader]);
        } else {
            if (tool.target == ToolTarget::Tags) {
                const auto shapeNames = TextsGet(kShapeTexts);
                int shape = std::to_underlying(tool.shape);
                if (ImGui::Combo(TextLabel(Text::Shape), &shape, shapeNames.data(),
                                 static_cast<int>(shapeNames.size()))) {
                    tool.shape = static_cast<ToolShape>(shape);
                }
            } else {
                if (CanvasState* canvas = WindowCanvasGet(window)) {
                    ImGui::Checkbox(TextLabel(Text::RulerSnap), &canvas->rulerSnap);
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
                        ImGui::SetTooltip("%s", TextGet(Text::RulerSnapTip));
                    }
                    ImGui::SameLine();
                    ImGui::Checkbox(TextLabel(Text::RulerSymmetry), &canvas->symmetryEnabled);
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
                        ImGui::SetTooltip("%s", TextGet(Text::RulerSymmetryTip));
                    }
                    if (Ruler* persp = AppActivePerspectiveRuler(*canvas)) {
                        if (tool.shape == ToolShape::Box) {
                            constexpr std::array<const char*, std::to_underlying(PerspectivePlane::Count_)>
                                kPlaneNames = {"2D", "XY", "XZ", "YZ"};
                            int plane = std::to_underlying(canvas->selectionPlane);
                            if (ImGui::Combo(TextLabel(Text::RulerPerspectiveAxis), &plane, kPlaneNames.data(),
                                             static_cast<int>(kPlaneNames.size()))) {
                                canvas->selectionPlane = static_cast<PerspectivePlane>(plane);
                            }
                        } else if (tool.shape == ToolShape::Lasso) {
                            constexpr std::array<Text, kPerspectiveAxesMax + 1> kAxisTexts = {
                                Text::RulerPerspectiveAxisAuto,
                                Text::RulerPerspectiveAxisVp1,
                                Text::RulerPerspectiveAxisVp2,
                                Text::RulerPerspectiveAxisVp3,
                            };
                            const auto axisNames = TextsGet(kAxisTexts);
                            int activeAxis = static_cast<int>(persp->perspective.selectedAxis);
                            if (ImGui::Combo(TextLabel(Text::RulerPerspectiveAxis), &activeAxis, axisNames.data(),
                                             static_cast<int>(axisNames.size()))) {
                                persp->perspective.selectedAxis = static_cast<std::uint8_t>(activeAxis);
                            }
                        }
                    }
                    ImGui::Separator();
                }
                const auto shapeNames = TextsGet(kSelectionShapeTexts);
                int shape = std::to_underlying(tool.shape) - std::to_underlying(ToolShape::Box);
                if (ImGui::Combo(TextLabel(Text::Shape), &shape, shapeNames.data(),
                                 static_cast<int>(shapeNames.size()))) {
                    tool.shape = static_cast<ToolShape>(shape + std::to_underlying(ToolShape::Box));
                }
            }
            if (tool.target == ToolTarget::Tags) {
                // Tags only gain or lose tiles; any other operation adds.
                constexpr std::array kTagOps = {SelectionOp::Add, SelectionOp::Subtract};
                const auto opNames = TextsGet(std::array{Text::SelectionAdd, Text::SelectionSubtract});
                int op = tool.selectionOp == SelectionOp::Subtract ? 1 : 0;
                if (ImGui::Combo(TextLabel(Text::SelectionOpLabel), &op, opNames.data(),
                                 static_cast<int>(opNames.size()))) {
                    ActionRequestPush(window, ActionId::SelectionOp,
                                      std::to_underlying(kTagOps[static_cast<std::size_t>(op)]));
                }
                TagsEdit(window);
            } else {
                const auto opNames = TextsGet(kSelectionOpTexts);
                int op = std::to_underlying(tool.selectionOp);
                if (ImGui::Combo(TextLabel(Text::SelectionOpLabel), &op, opNames.data(),
                                 static_cast<int>(opNames.size()))) {
                    ActionRequestPush(window, ActionId::SelectionOp, static_cast<std::uint32_t>(op));
                }
            }
        }
    }
    ImGui::End();
}

// keybinds.json's form of the slot's keys, to edit: Enter binds the slot to them in place of its keys, empty unbinds
// it.
void SlotKeysEdit(Window window, std::uint32_t slot) noexcept {
    std::array<char, 64>& text = gUiState.slotKeys[window];
    if (ImGui::IsWindowAppearing()) {
        text = {};
        gUiState.slotKeysInvalid[window] = false;
        const KeymapState& keymap = gAppState.keymap;
        const auto binding = std::ranges::find_if(
            keymap.bindings, [&](const KeyBinding& b) { return b.action == ActionId::ToolbarSlot && b.arg == slot; });
        if (binding != keymap.bindings.end()) {
            const std::string keys = KeyBindingKeys(*binding);
            std::copy_n(keys.begin(), std::min(keys.size(), text.size() - 1), text.begin());
        }
        ImGui::SetKeyboardFocusHere();
    }
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10.0f);
    if (ImGui::InputText(TextLabel(Text::Keys), text.data(), text.size(), ImGuiInputTextFlags_EnterReturnsTrue)) {
        if (KeymapBind(gAppState.keymap, text.data(), ActionId::ToolbarSlot, slot, ActionContext::Canvas)) {
            ImGui::CloseCurrentPopup();
        } else {
            gUiState.slotKeysInvalid[window] = true;
        }
    }
    if (gUiState.slotKeysInvalid[window]) {
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(230, 80, 70, 255));
        ImGui::TextUnformatted(TextGet(Text::KeysInvalid));
        ImGui::PopStyleColor();
    }
    ImGui::TextDisabled("%s", TextGet(Text::KeysHelp));
}

// Segoe MDL2 Assets / Segoe Fluent Icons UTF-8 codepoints (present in both segmdl2.ttf and SegoeIcons.ttf).
[[nodiscard]] const char* ToolIcon(const ToolState& tool) noexcept {
    if (gUiState.fontIcons.empty()) {
        return "";
    }
    switch (tool.target) {
        case ToolTarget::Layer:
            return tool.blendMode == BlendMode::Erase ? "\xEE\x9D\x9C" : "\xEE\x9E\x90"; // EraseTool / Color Palette
        case ToolTarget::Selection:
            return tool.shape == ToolShape::Lasso ? "\xEF\x90\x88" : "\xEE\xBC\xA0"; // LassoSelect / SelectAll
        case ToolTarget::Tags:
            return "\xEE\xA3\xAC"; // Tag
        case ToolTarget::Color:
            return "\xEE\xBC\xBC"; // Eyedropper
        case ToolTarget::ExportZone:
            return "\xEE\xA2\x98"; // Upload / Export
        case ToolTarget::Ruler:
            return "\xEE\xB5\x9E"; // Ruler (U+ED5E)
        case ToolTarget::Liquify:
            return "\xEE\x9F\x84"; // Liquify / Brush swirl
    }
    return "";
}

[[nodiscard]] const char* CategoryName(const ToolsState& tools, const ToolbarSlot& slot) noexcept {
    const ToolState* first = slot.tools.empty() ? nullptr : ToolFind(tools, slot.tools.front());
    if (!first) {
        return "";
    }
    switch (first->target) {
        case ToolTarget::Layer:
            return first->blendMode == BlendMode::Erase ? "Erase" : "Paint";
        case ToolTarget::Selection:
            return "Select";
        case ToolTarget::Tags:
            return "Tag";
        case ToolTarget::ExportZone:
            return "Export";
        case ToolTarget::Color:
            return "Eyedropper";
        case ToolTarget::Ruler:
            return "Ruler";
        case ToolTarget::Liquify:
            return "Liquify";
    }
    return "";
}

[[nodiscard]] std::array<char, 96> ToolButtonLabel(const ToolState& tool) noexcept {
    std::array<char, 96> label{};
    const char* icon = ToolIcon(tool);
    if (*icon != '\0') {
        std::format_to_n(label.data(), label.size() - 1, "{} {}", icon, tool.name.data());
    } else {
        std::format_to_n(label.data(), label.size() - 1, "{}", tool.name.data());
    }
    return label;
}

// Icon-only button per tool category in the toolbar. Clicking picks the category (or cycles its tools when active),
// hovering shows the category/active tool name and shortcut, and right-clicking edits its shortcut key.
void ToolbarWindow(Window window, ToolsState& tools) noexcept {
    ZoneScopedN("ToolbarWindow");
    if (ImGui::Begin(TextLabel(Text::Toolbar), &gUiState.toolbarShown[window])) {
        const ImGuiStyle& style = ImGui::GetStyle();
        const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
        float lastRight = 0.0f;
        for (std::size_t i = 0; i < tools.slots.size(); ++i) {
            const ToolbarSlot& slot = tools.slots[i];
            const bool active = tools.slot == slot.id;
            const ToolState* tool =
                ToolFind(tools, active && std::ranges::contains(slot.tools, tools.current) ? tools.current : slot.last);
            const char* icon = tool ? ToolIcon(*tool) : "";
            const char* catName = CategoryName(tools, slot);
            const char* buttonText = *icon != '\0' ? icon : catName;
            const float width = ImGui::CalcTextSize(buttonText, nullptr, true).x + (style.FramePadding.x * 2.0f);
            if (i > 0 && lastRight + style.ItemSpacing.x + width <= right) {
                ImGui::SameLine();
            }
            ImGui::PushID(static_cast<int>(slot.id));
            if (active) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetColorU32(ImGuiCol_ButtonActive));
            }
            if (ImGui::Button(buttonText)) {
                ActionRequestPush(window, ActionId::ToolbarSlot, slot.id);
            }
            if (active) {
                ImGui::PopStyleColor();
            }
            const ImVec2 max = ImGui::GetItemRectMax();
            lastRight = max.x;
            if (slot.tools.size() > 1) {
                const float size = std::floor(ImGui::GetFontSize() * 0.4f);
                ImGui::GetWindowDrawList()->AddTriangleFilled(
                    ImVec2(max.x - size, max.y), max, ImVec2(max.x, max.y - size), ImGui::GetColorU32(ImGuiCol_Text));
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
                const char* keys = BindingKeys(ActionId::ToolbarSlot, slot.id);
                const char* activeName = tool ? tool->name.data() : "";
                if (*keys != '\0') {
                    ImGui::SetTooltip("%s (%s)", activeName, keys);
                } else {
                    ImGui::SetTooltip("%s", activeName);
                }
            }
            if (ImGui::BeginPopupContextItem("slot")) {
                SlotKeysEdit(window, slot.id);
                ImGui::EndPopup();
            }
            ImGui::PopID();
        }
    }
    ImGui::End();
}

// The active category's tools: a click picks one, a double-click renames it. Right-click one to rename, duplicate, or
// delete it.
void ToolsWindow(Window window, ToolsState& tools) noexcept {
    ZoneScopedN("ToolsWindow");
    if (ImGui::Begin(TextLabel(Text::Tools), &gUiState.toolsShown[window])) {
        ToolbarSlot* slot = ToolbarSlotFind(tools, tools.slot);
        if (!slot) {
            ImGui::TextDisabled("%s", TextGet(Text::NoSlot));
        } else {
            std::uint32_t& renaming = gUiState.toolRenaming[window];
            for (const std::uint32_t id : slot->tools) {
                ToolState* tool = ToolFind(tools, id);
                if (!tool) {
                    continue;
                }
                ImGui::PushID(static_cast<int>(id));
                if (renaming == id) {
                    ImGui::SetNextItemWidth(-FLT_MIN);
                    if (ImGui::IsWindowAppearing() || !ImGui::IsAnyItemActive()) {
                        ImGui::SetKeyboardFocusHere();
                    }
                    const bool entered =
                        ImGui::InputText("##rename", tool->name.data(), tool->name.size(),
                                         ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
                    if (entered || ImGui::IsItemDeactivated()) {
                        renaming = 0;
                    }
                } else {
                    const auto label = ToolButtonLabel(*tool);
                    if (ImGui::Selectable(label.data(), id == tools.current, ImGuiSelectableFlags_AllowDoubleClick)) {
                        ActionRequestPush(window, ActionId::ToolSelect, id);
                        if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                            renaming = id;
                        }
                    }
                    if (ImGui::BeginPopupContextItem("tool")) {
                        if (ImGui::MenuItem(TextLabel(Text::ToolRename))) {
                            renaming = id;
                        }
                        MenuAction(window, Text::ToolDuplicate, ActionId::ToolDuplicate, false, id);
                        MenuAction(window, Text::ToolDelete, ActionId::ToolDelete, false, id);
                        ImGui::EndPopup();
                    }
                }
                ImGui::PopID();
            }
        }
    }
    ImGui::End();
}

// Canvas to view DIPs as in the renderer, then to client pixels around the view's floored center.
[[nodiscard]] ImVec2 CanvasToScreen(const CanvasViewState& view, float dpiScale, double x, double y) noexcept {
    const Viewport& viewport = view.viewport;
    const float c = std::cos(viewport.rot);
    const float s = std::sin(viewport.rot);
    const float centerX = static_cast<float>(view.rect.x) + std::floor(static_cast<float>(view.rect.width) * 0.5f);
    const float centerY = static_cast<float>(view.rect.y) + std::floor(static_cast<float>(view.rect.height) * 0.5f);
    const float scale = dpiScale;
    const auto dx = static_cast<float>(x - viewport.posX);
    const auto dy = static_cast<float>(y - viewport.posY);
    return ImVec2(centerX + (((dx * c) - (dy * s)) * viewport.zoomX * scale),
                  centerY + (((dx * s) + (dy * c)) * viewport.zoomY * scale));
}

[[nodiscard]] TagPoint ScreenToCanvas(const CanvasViewState& view, float dpiScale, ImVec2 pos) noexcept {
    const Viewport& viewport = view.viewport;
    const double c = std::cos(viewport.rot);
    const double s = std::sin(viewport.rot);
    const double centerX = static_cast<double>(view.rect.x) + std::floor(static_cast<double>(view.rect.width) * 0.5);
    const double centerY = static_cast<double>(view.rect.y) + std::floor(static_cast<double>(view.rect.height) * 0.5);
    const double u = (pos.x - centerX) / (viewport.zoomX * dpiScale);
    const double v = (pos.y - centerY) / (viewport.zoomY * dpiScale);
    return TagPoint{.x = viewport.posX + (u * c) + (v * s), .y = viewport.posY - (u * s) + (v * c)};
}

// Outlines every tile of the view on screen, labeled with its atlas cell and grid position. Drawn behind the UI
// windows, over the canvas.
void TileCellsOverlay(const CanvasViewState* view, const WindowState& windowState) noexcept {
    ZoneScopedN("TileCellsOverlay");
    const Viewport& viewport = view->viewport;
    const auto toScreen = [&](double x, double y) {
        return CanvasToScreen(*view, windowState.dpiScale, x, y);
    };

    ImDrawList* drawList = ImGui::GetBackgroundDrawList();
    constexpr auto kSize = static_cast<double>(kTileSize);
    const CanvasState& canvas = gAppState.canvases[view->canvas];
    const TileMip level = TileLevelForZoom(viewport.zoomX, gAppState.tileLodBias);
    for (const TileState& tile : canvas.tiles) {
        if (!TileDrawn(canvas, tile, level)) {
            continue;
        }
        const TileGridPos gridPos = TileKeyGridPos(tile.key);
        const double x = static_cast<double>(gridPos.x) * kSize;
        const double y = static_cast<double>(gridPos.y) * kSize;
        drawList->AddQuad(toScreen(x, y), toScreen(x + kSize, y), toScreen(x + kSize, y + kSize),
                          toScreen(x, y + kSize), IM_COL32(255, 0, 255, 255));

        std::array<char, 64> text{};
        const auto layer = static_cast<Layer>((tile.key & kTileLayerMask) >> kTileLayerBitOffset);
        std::format_to_n(text.data(), text.size() - 1, "p{} b{}\n{}, {}\nL{} m{}", TileAtlasCellPage(tile.cell),
                         TileAtlasCellBlock(tile.cell), gridPos.x, gridPos.y, layer, TileKeyMip(tile.key));
        const ImVec2 center = toScreen(x + (kSize * 0.5), y + (kSize * 0.5));
        const ImVec2 textSize = ImGui::CalcTextSize(text.data());
        const ImVec2 pos(center.x - (textSize.x * 0.5f), center.y - (textSize.y * 0.5f));
        // Shadowed so it reads over any paint.
        drawList->AddText(ImVec2(pos.x + 1.0f, pos.y + 1.0f), IM_COL32_BLACK, text.data());
        drawList->AddText(pos, IM_COL32_WHITE, text.data());
    }
}

// While a Tags tool is current: the checked tags' tiles in their colors, and the tiles a drag is going over with its
// shape. Otherwise the tiles carrying every selected tag, only with the tagZoneShown preference. Each row's run of
// tiles is one quad. Behind the UI windows.
void TagsOverlay(const CanvasViewState* view, const WindowState& windowState, const ToolsState& tools) noexcept {
    const CanvasState& canvas = gAppState.canvases[view->canvas];
    std::uint64_t shown = 0;
    if (ToolCurrent(tools).target == ToolTarget::Tags) {
        shown = canvas.tagsChecked;
    }
    shown &= canvas.tags;
    const bool selectedShown =
        gUiState.preferences.tagZoneShown && canvas.tagsSelected != 0 && ToolCurrent(tools).target != ToolTarget::Tags;
    const TagDragState& drag = gAppState.tagDrag;
    if (shown == 0 && !selectedShown && drag.view != view->id) {
        return;
    }
    ZoneScopedN("TagsOverlay");
    ImDrawList* drawList = ImGui::GetBackgroundDrawList();
    constexpr auto kSize = static_cast<double>(kTileSize);
    const auto runDraw = [&](TileGridPos first, std::int32_t lastX, ImU32 color) {
        const double x0 = static_cast<double>(first.x) * kSize;
        const double x1 = static_cast<double>(lastX + 1) * kSize;
        const double y0 = static_cast<double>(first.y) * kSize;
        const double y1 = y0 + kSize;
        drawList->AddQuadFilled(CanvasToScreen(*view, windowState.dpiScale, x0, y0),
                                CanvasToScreen(*view, windowState.dpiScale, x1, y0),
                                CanvasToScreen(*view, windowState.dpiScale, x1, y1),
                                CanvasToScreen(*view, windowState.dpiScale, x0, y1), color);
    };
    // Sorted grid positions run along rows.
    const auto runsDraw = [&](auto&& positions, ImU32 color) {
        bool open = false;
        TileGridPos first{};
        std::int32_t lastX = 0;
        for (const TileGridPos pos : positions) {
            if (open && pos.y == first.y && pos.x == lastX + 1) {
                lastX = pos.x;
                continue;
            }
            if (open) {
                runDraw(first, lastX, color);
            }
            open = true;
            first = pos;
            lastX = pos.x;
        }
        if (open) {
            runDraw(first, lastX, color);
        }
    };
    // The tiles carrying every tag of `mask`: a faint fill, and a line along every tile side the zone does not continue
    // past. One tag's zone is in its color, several tags' in the accent.
    constexpr float kThickness = 1.0f;
    std::vector<TileKey> keys;
    const auto zoneDraw = [&](std::uint64_t mask) {
        keys.clear();
        for (const TagTile& tile : canvas.tagTiles) {
            if ((tile.tags & mask) == mask) {
                keys.push_back(tile.gridPos);
            }
        }
        ImVec4 color = ImGui::GetStyleColorVec4(ImGuiCol_CheckMark);
        if (std::has_single_bit(mask)) {
            color = TagColor(canvas.tagHues[static_cast<std::size_t>(std::countr_zero(mask))], 1.0f);
        }
        runsDraw(keys | std::views::transform(TileKeyGridPos),
                 ImGui::GetColorU32(ImVec4(color.x, color.y, color.z, 0.12f)));
        const ImU32 edge = ImGui::GetColorU32(ImVec4(color.x, color.y, color.z, 0.9f));
        const auto tagged = [&](TileAxis x, TileAxis y) {
            return std::ranges::binary_search(keys, TileKeyMake(0, 0, TileGridPos{.x = x, .y = y}));
        };
        const auto side = [&](double x0, double y0, double x1, double y1) {
            drawList->AddLine(CanvasToScreen(*view, windowState.dpiScale, x0, y0),
                              CanvasToScreen(*view, windowState.dpiScale, x1, y1), edge, kThickness);
        };
        for (const TileKey key : keys) {
            const TileGridPos pos = TileKeyGridPos(key);
            const double x0 = static_cast<double>(pos.x) * kSize;
            const double y0 = static_cast<double>(pos.y) * kSize;
            const double x1 = x0 + kSize;
            const double y1 = y0 + kSize;
            if (!tagged(pos.x, pos.y - 1)) {
                side(x0, y0, x1, y0);
            }
            if (!tagged(pos.x, pos.y + 1)) {
                side(x0, y1, x1, y1);
            }
            if (!tagged(pos.x - 1, pos.y)) {
                side(x0, y0, x0, y1);
            }
            if (!tagged(pos.x + 1, pos.y)) {
                side(x1, y0, x1, y1);
            }
        }
    };
    for (std::uint32_t tag = 0; tag < kTagMax; ++tag) {
        if ((shown & (std::uint64_t{1} << tag)) != 0) {
            zoneDraw(std::uint64_t{1} << tag);
        }
    }
    if (selectedShown) {
        zoneDraw(canvas.tagsSelected);
    }

    // Over a shown zone, every tag of the tile under the pointer.
    const ImVec2 mouse = ImGui::GetMousePos();
    if (drag.view != view->id && ImGui::IsMousePosValid() && !ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow)
        && !ImGui::IsAnyItemActive() && mouse.x >= static_cast<float>(view->rect.x)
        && mouse.x < static_cast<float>(view->rect.x + view->rect.width) && mouse.y >= static_cast<float>(view->rect.y)
        && mouse.y < static_cast<float>(view->rect.y + view->rect.height)) {
        const TagPoint point = ScreenToCanvas(*view, windowState.dpiScale, ImGui::GetMousePos());
        const TileKey key = TileKeyMake(0, 0,
                                        TileGridPos{.x = static_cast<TileAxis>(std::floor(point.x / kSize)),
                                                    .y = static_cast<TileAxis>(std::floor(point.y / kSize))});
        const auto tile = std::ranges::lower_bound(canvas.tagTiles, key, {}, &TagTile::gridPos);
        const std::uint64_t tags = tile != canvas.tagTiles.end() && tile->gridPos == key ? tile->tags & canvas.tags : 0;
        if ((tags & shown) != 0 || (selectedShown && (tags & canvas.tagsSelected) == canvas.tagsSelected)) {
            ImGui::BeginTooltip();
            const float swatch = ImGui::GetTextLineHeight();
            for (std::uint32_t tag = 0; tag < kTagMax; ++tag) {
                if ((tags & (std::uint64_t{1} << tag)) == 0) {
                    continue;
                }
                ImGui::PushID(static_cast<int>(tag));
                ImGui::ColorButton("##color", TagColor(canvas.tagHues[tag], 1.0f),
                                   ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoPicker,
                                   ImVec2(swatch, swatch));
                ImGui::SameLine();
                ImGui::TextUnformatted(canvas.tagNames[tag].data());
                ImGui::PopID();
            }
            ImGui::EndTooltip();
        }
    }

    if (drag.view != view->id) {
        return;
    }
    const std::vector<TileKey> covered = TagShapeTiles(drag.shape, drag.points);
    runsDraw(covered | std::views::transform(TileKeyGridPos), IM_COL32(255, 255, 255, 50));
    const ImU32 accent = ImGui::GetColorU32(ImGuiCol_CheckMark);
    if (drag.shape == ToolShape::Box) {
        const TagPoint a = drag.points.front();
        const TagPoint b = drag.points.back();
        drawList->AddQuad(CanvasToScreen(*view, windowState.dpiScale, a.x, a.y),
                          CanvasToScreen(*view, windowState.dpiScale, b.x, a.y),
                          CanvasToScreen(*view, windowState.dpiScale, b.x, b.y),
                          CanvasToScreen(*view, windowState.dpiScale, a.x, b.y), accent);
        return;
    }
    std::vector<ImVec2> points;
    points.reserve(drag.points.size());
    for (const TagPoint point : drag.points) {
        points.push_back(CanvasToScreen(*view, windowState.dpiScale, point.x, point.y));
    }
    drawList->AddPolyline(points.data(), static_cast<int>(points.size()), accent, 1.0f,
                          drag.shape == ToolShape::Lasso ? ImDrawFlags_Closed : ImDrawFlags_None);
}

// Draws a crisp 1px alternating black/white 8px-period marching ants outline around a closed screen-space polygon.
void DrawMarchingAntsPolygon(ImDrawList* drawList, std::span<const ImVec2> pts, std::uint8_t dash) noexcept {
    if (pts.size() < 2) {
        return;
    }
    constexpr float kPeriod = 8.0f;
    constexpr float kDash = 4.0f;
    const float phase = static_cast<float>(dash & 7u);
    const std::size_t edgeCount = pts.size() >= 3 ? pts.size() : 1;
    float accum = 0.0f;
    for (std::size_t i = 0; i < edgeCount; ++i) {
        const ImVec2 a = pts[i];
        const ImVec2 b = pts[(i + 1) % pts.size()];
        const float dx = b.x - a.x;
        const float dy = b.y - a.y;
        const float len = std::hypot(dx, dy);
        if (len <= 1e-4f) {
            continue;
        }
        const float invLen = 1.0f / len;
        float pos = 0.0f;
        while (pos < len) {
            const float cycle = std::fmod(accum + pos + phase, kPeriod);
            const bool white = cycle < kDash;
            const float step = std::min(len - pos, (white ? kDash : kPeriod) - cycle);
            if (step > 0.0f) {
                const float t0 = pos * invLen;
                const float t1 = (pos + step) * invLen;
                drawList->AddLine(ImVec2(a.x + (dx * t0), a.y + (dy * t0)), ImVec2(a.x + (dx * t1), a.y + (dy * t1)),
                                  white ? IM_COL32(255, 255, 255, 255) : IM_COL32(0, 0, 0, 255), 1.0f);
            }
            pos += std::max(step, 0.5f);
        }
        accum += len;
    }
}

// Marching ants outline for non-selection lasso tools (Paint Lasso, Erase Lasso, Tag Lasso), including mirrored/rotated
// symmetry contours. Select Lasso already renders pixel-exact marching ants in tile.ps.hlsl. Behind the UI windows.
void LassoOverlay(const CanvasViewState* view, const WindowState& windowState) noexcept {
    ImDrawList* drawList = ImGui::GetBackgroundDrawList();
    const float dpi = windowState.dpiScale;
    const std::uint8_t dash = gAppState.selectionDash;

    const StrokeState& stroke = gAppState.stroke;
    if (stroke.canvas == view->canvas && !stroke.ended && stroke.shape == StrokeShape::FillLasso) {
        constexpr std::size_t kFirstVertex = 1;
        if (stroke.dabs.size() > kFirstVertex + 1) {
            const double originX = static_cast<double>(stroke.origin.x) * kTileSize;
            const double originY = static_cast<double>(stroke.origin.y) * kTileSize;
            std::vector<ImVec2> contour;
            std::size_t start = kFirstVertex;
            while (start < stroke.dabs.size()) {
                std::size_t end = start + 1;
                while (end < stroke.dabs.size() && stroke.dabs[end].radius <= 0.5f) {
                    ++end;
                }
                contour.clear();
                contour.reserve(end - start);
                for (std::size_t i = start; i < end; ++i) {
                    contour.push_back(
                        CanvasToScreen(*view, dpi, originX + stroke.dabs[i].x, originY + stroke.dabs[i].y));
                }
                DrawMarchingAntsPolygon(drawList, contour, dash);
                start = end;
            }
        }
    }

    const TagDragState& drag = gAppState.tagDrag;
    if (drag.view != kCanvasViewInvalid && drag.shape == ToolShape::Lasso
        && gAppState.canvasViews[drag.view].canvas == view->canvas && drag.points.size() >= 2) {
        std::vector<ImVec2> pts;
        pts.reserve(drag.points.size());
        for (const TagPoint pt : drag.points) {
            pts.push_back(CanvasToScreen(*view, dpi, pt.x, pt.y));
        }
        DrawMarchingAntsPolygon(drawList, pts, dash);
    }
}

// Shows the pixel dimensions (AABB width x height) in a compact badge below the active selection. Behind the UI.
void SelectionSizeOverlay(const CanvasViewState* view, const WindowState& windowState) noexcept {
    const CanvasState& canvas = gAppState.canvases[view->canvas];
    const SelectionBounds& bounds = canvas.selectionBounds;
    if (canvas.selection == kLayerInvalid || SelectionEmpty(bounds)) {
        return;
    }
    ZoneScopedN("SelectionSizeOverlay");
    const float dpi = windowState.dpiScale;
    const ImVec2 c0 = CanvasToScreen(*view, dpi, bounds.minX, bounds.minY);
    const ImVec2 c1 = CanvasToScreen(*view, dpi, bounds.maxX, bounds.minY);
    const ImVec2 c2 = CanvasToScreen(*view, dpi, bounds.maxX, bounds.maxY);
    const ImVec2 c3 = CanvasToScreen(*view, dpi, bounds.minX, bounds.maxY);
    const float screenMinX = std::min({c0.x, c1.x, c2.x, c3.x});
    const float screenMaxX = std::max({c0.x, c1.x, c2.x, c3.x});
    const float screenMinY = std::min({c0.y, c1.y, c2.y, c3.y});
    const float screenMaxY = std::max({c0.y, c1.y, c2.y, c3.y});
    const auto viewLeft = static_cast<float>(view->rect.x);
    const auto viewTop = static_cast<float>(view->rect.y);
    const auto viewRight = static_cast<float>(view->rect.x + view->rect.width);
    const auto viewBottom = static_cast<float>(view->rect.y + view->rect.height);
    if (screenMaxX < viewLeft || screenMinX > viewRight || screenMaxY < viewTop || screenMinY > viewBottom) {
        return;
    }

    const auto widthPx = std::max<std::int64_t>(1, static_cast<std::int64_t>(std::llround(bounds.maxX - bounds.minX)));
    const auto heightPx =
        std::max<std::int64_t>(1, static_cast<std::int64_t>(std::llround(bounds.maxY - bounds.minY)));
    std::array<char, 64> text{};
    std::format_to_n(text.data(), text.size() - 1, "{} × {} px", widthPx, heightPx);

    ImDrawList* drawList = ImGui::GetBackgroundDrawList();
    ImFont* font = ImGui::GetFont();
    const float fontSize = ImGui::GetFontSize() * 0.85f;
    const float padX = std::round(5.0f * dpi);
    const float padY = std::round(2.0f * dpi);
    const float margin = std::round(4.0f * dpi);
    const ImVec2 extent = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, text.data());
    const float badgeW = extent.x + (padX * 2.0f);
    const float badgeH = extent.y + (padY * 2.0f);
    const float x = std::clamp(((screenMinX + screenMaxX) * 0.5f) - (badgeW * 0.5f), viewLeft + margin,
                               std::max(viewLeft + margin, viewRight - badgeW - margin));
    const float y = std::clamp(screenMaxY + margin, viewTop + margin,
                               std::max(viewTop + margin, viewBottom - badgeH - margin));
    const ImVec2 bgMin(std::floor(x), std::floor(y));
    const ImVec2 bgMax(std::ceil(bgMin.x + badgeW), std::ceil(bgMin.y + badgeH));
    drawList->AddRectFilled(bgMin, bgMax, IM_COL32(22, 24, 28, 200), std::round(2.0f * dpi));
    drawList->AddText(font, fontSize, ImVec2(bgMin.x + padX, bgMin.y + padY), IM_COL32(225, 230, 235, 240),
                      text.data());
}

[[nodiscard]] float EffectiveDisplayPpi(float dpiScale) noexcept {
    if (gAppState.displayPpi > 0.0f) {
        return std::clamp(gAppState.displayPpi, kDisplayPpiMin, kDisplayPpiMax);
    }
    return std::clamp(96.0f * dpiScale, kDisplayPpiMin, kDisplayPpiMax);
}

// Canvas-aligned reference grid shown only while the viewport is moving (pan, zoom or rotate), colored by a zoom
// heat gradient relative to the target canvas DPI, with power-of-2 LOD subdivision and crossfade between LODn and
// LODn+1.
void MoveGridOverlay(const CanvasViewState* view, const WindowState& windowState) noexcept {
    if (!gUiState.preferences.moveGridEnabled) {
        return;
    }
    struct ViewGridTrack {
        Viewport last{};
        float alpha{0.0f};
        bool initialized{false};
    };
    static std::array<ViewGridTrack, kCanvasViewMax> tracks{};
    if (view->id >= kCanvasViewMax) {
        return;
    }
    ViewGridTrack& track = tracks[view->id];
    const Viewport& vp = view->viewport;
    const bool navigating =
        gAppState.navigate.mode != NavigateMode::None && gAppState.navigate.view == view->id;
    const bool changed = track.initialized
                      && (vp.posX != track.last.posX || vp.posY != track.last.posY || vp.zoomX != track.last.zoomX
                          || vp.zoomY != track.last.zoomY || vp.rot != track.last.rot);
    track.last = vp;
    track.initialized = true;

    const float dt = std::clamp(ImGui::GetIO().DeltaTime, 1.0f / 240.0f, 0.1f);
    if (navigating || changed) {
        track.alpha = std::min(1.0f, track.alpha + (dt / 0.08f));
    } else {
        track.alpha = std::max(0.0f, track.alpha - (dt / 0.35f));
    }
    if (track.alpha <= 0.001f) {
        return;
    }

    ZoneScopedN("MoveGridOverlay");
    const float dpi = windowState.dpiScale;
    const float effectivePpi = EffectiveDisplayPpi(dpi);
    const float canvasDpi = std::clamp(gAppState.canvasDpi, kCanvasDpiMin, kCanvasDpiMax);
    const float density = std::clamp(gUiState.preferences.moveGridDensity, 0.25f, 4.0f);
    const float zoom = std::max(1e-6f, 0.5f * (std::abs(vp.zoomX) + std::abs(vp.zoomY)));
    const double screenPxPerCanvasPx = static_cast<double>(zoom) * static_cast<double>(dpi);

    const float baseOpacity = track.alpha * std::clamp(gUiState.preferences.moveGridOpacity, 0.05f, 0.8f);
    if (baseOpacity <= 0.002f) {
        return;
    }

    // Power-of-2 LOD anchored to canvasDpi (1 canvas inch), targeting ~0.5 physical inch / density on screen.
    const double baseCanvasSpacing = static_cast<double>(canvasDpi);
    const double targetScreenSpacing = (static_cast<double>(effectivePpi) * 0.5) / static_cast<double>(density);
    const double idealCanvasSpacing = targetScreenSpacing / screenPxPerCanvasPx;
    const double lodFloat = std::log2(std::max(1e-9, idealCanvasSpacing / baseCanvasSpacing));
    const double lodN = std::floor(lodFloat);
    const float frac = std::clamp(static_cast<float>(lodFloat - lodN), 0.0f, 1.0f);
    const float smoothFrac = frac * frac * (3.0f - (2.0f * frac));
    const double spacingN = baseCanvasSpacing * std::pow(2.0, lodN);

    // Zoom heat gradient based on |log2(zoom / targetZoom)| relative to 1:1 physical canvas DPI.
    const float targetZoom = effectivePpi / (canvasDpi * dpi);
    const float currentDpi = effectivePpi / static_cast<float>(screenPxPerCanvasPx);
    const float dev = std::abs(std::log2(std::max(1e-6f, zoom / targetZoom)));
    ImVec4 heat{};
    if (dev <= 0.5f) {
        heat = ImVec4(0.70f, 0.82f, 0.95f, 1.0f); // cool / neutral
    } else if (dev <= 2.0f) {
        const float t = (dev - 0.5f) / 1.5f;
        heat = ImVec4(0.70f + (0.28f * t), 0.82f - (0.06f * t), 0.95f - (0.70f * t), 1.0f); // -> warm amber
    } else {
        const float t = std::clamp((dev - 2.0f) / 1.5f, 0.0f, 1.0f);
        heat = ImVec4(0.98f - (0.03f * t), 0.76f - (0.46f * t), 0.25f - (0.03f * t), 1.0f); // -> hot red-orange
    }
    const float alphaMajor = baseOpacity;
    const float alphaMinor = baseOpacity * (1.0f - smoothFrac);
    const ImU32 majorColor = ImGui::GetColorU32(ImVec4(heat.x, heat.y, heat.z, alphaMajor));
    const ImU32 minorColor = ImGui::GetColorU32(ImVec4(heat.x, heat.y, heat.z, alphaMinor));
    const ImU32 originColor =
        ImGui::GetColorU32(ImVec4(heat.x, heat.y, heat.z, std::min(1.0f, baseOpacity * 2.0f)));
    const bool drawMinor = alphaMinor > 0.002f;

    // Find visible canvas AABB from the 4 corners of view->rect.
    const float rx0 = static_cast<float>(view->rect.x);
    const float ry0 = static_cast<float>(view->rect.y);
    const float rx1 = static_cast<float>(view->rect.x + view->rect.width);
    const float ry1 = static_cast<float>(view->rect.y + view->rect.height);
    const std::array<TagPoint, 4> corners = {
        ScreenToCanvas(*view, dpi, ImVec2(rx0, ry0)),
        ScreenToCanvas(*view, dpi, ImVec2(rx1, ry0)),
        ScreenToCanvas(*view, dpi, ImVec2(rx1, ry1)),
        ScreenToCanvas(*view, dpi, ImVec2(rx0, ry1)),
    };
    double minX = corners[0].x;
    double maxX = corners[0].x;
    double minY = corners[0].y;
    double maxY = corners[0].y;
    for (std::size_t i = 1; i < corners.size(); ++i) {
        minX = std::min(minX, corners[i].x);
        maxX = std::max(maxX, corners[i].x);
        minY = std::min(minY, corners[i].y);
        maxY = std::max(maxY, corners[i].y);
    }

    const auto ix0 = static_cast<std::int64_t>(std::floor(minX / spacingN));
    const auto ix1 = static_cast<std::int64_t>(std::ceil(maxX / spacingN));
    const auto iy0 = static_cast<std::int64_t>(std::floor(minY / spacingN));
    const auto iy1 = static_cast<std::int64_t>(std::ceil(maxY / spacingN));

    constexpr std::int64_t kMaxLinesPerAxis = 512;
    ImDrawList* drawList = ImGui::GetBackgroundDrawList();
    if (ix1 - ix0 <= kMaxLinesPerAxis) {
        for (std::int64_t ix = ix0; ix <= ix1; ++ix) {
            const bool isMajor = (ix & 1) == 0;
            if (!isMajor && !drawMinor) {
                continue;
            }
            const double cx = static_cast<double>(ix) * spacingN;
            const ImVec2 a = CanvasToScreen(*view, dpi, cx, minY);
            const ImVec2 b = CanvasToScreen(*view, dpi, cx, maxY);
            const ImU32 color = ix == 0 ? originColor : (isMajor ? majorColor : minorColor);
            drawList->AddLine(a, b, color, 1.0f);
        }
    }
    if (iy1 - iy0 <= kMaxLinesPerAxis) {
        for (std::int64_t iy = iy0; iy <= iy1; ++iy) {
            const bool isMajor = (iy & 1) == 0;
            if (!isMajor && !drawMinor) {
                continue;
            }
            const double cy = static_cast<double>(iy) * spacingN;
            const ImVec2 a = CanvasToScreen(*view, dpi, minX, cy);
            const ImVec2 b = CanvasToScreen(*view, dpi, maxX, cy);
            const ImU32 color = iy == 0 ? originColor : (isMajor ? majorColor : minorColor);
            drawList->AddLine(a, b, color, 1.0f);
        }
    }

    if (gUiState.preferences.moveGridShowScale) {
        ImFont* font = ImGui::GetFont();
        const float fontSize = ImGui::GetFontSize() * 0.85f;
        const std::string badge =
            spacingN >= 10.0
                ? std::format("{:.0f} px  |  {:.0f}/{:.0f} DPI  |  {:.0f}%", spacingN, currentDpi, canvasDpi,
                              zoom * 100.0f)
                : std::format("{:.2f} px  |  {:.0f}/{:.0f} DPI  |  {:.0f}%", spacingN, currentDpi, canvasDpi,
                              zoom * 100.0f);
        const ImVec2 extent = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, badge.c_str());
        const float padX = std::round(6.0f * dpi);
        const float padY = std::round(3.0f * dpi);
        const float margin = std::round(10.0f * dpi);
        const ImVec2 bgMin(rx0 + margin, ry1 - margin - extent.y - (padY * 2.0f));
        const ImVec2 bgMax(bgMin.x + extent.x + (padX * 2.0f), ry1 - margin);
        drawList->AddRectFilled(bgMin, bgMax, IM_COL32(22, 24, 28, static_cast<int>(190.0f * track.alpha)),
                                std::round(2.0f * dpi));
        drawList->AddText(font, fontSize, ImVec2(bgMin.x + padX, bgMin.y + padY),
                          ImGui::GetColorU32(ImVec4(heat.x, heat.y, heat.z, track.alpha)), badge.c_str());
    }
}

// Document-like frames and labels for every export zone of `view`'s canvas, plus resize handles on selected zones
// while an ExportZone tool is active and the preview box while creating one. Behind the UI windows.
void ExportZonesOverlay(const CanvasViewState* view, const WindowState& windowState, const ToolsState& tools,
                        bool uiHidden) noexcept {
    const CanvasState& canvas = gAppState.canvases[view->canvas];
    const bool toolActive = !uiHidden && ToolCurrent(tools).target == ToolTarget::ExportZone;
    const ExportZoneDragState& drag = gAppState.exportZoneDrag;
    const bool creating = !uiHidden && drag.mode == ExportZoneDragMode::Create && drag.view == view->id;
    if (!uiHidden && !toolActive && !gUiState.preferences.exportZoneFramesShown && !creating) {
        return;
    }
    if (canvas.exportZones.empty() && !creating) {
        return;
    }
    ZoneScopedN("ExportZonesOverlay");
    ImDrawList* drawList = ImGui::GetBackgroundDrawList();
    ImFont* font = ImGui::GetFont();
    const float fontSize = ImGui::GetFontSize() * 0.85f;
    const float dpi = windowState.dpiScale;
    const ImVec4 accentVec = ImGui::GetStyleColorVec4(ImGuiCol_CheckMark);
    const ImU32 accent = ImGui::GetColorU32(accentVec);
    const ImU32 frameIdle = IM_COL32(120, 128, 140, 220);
    const ImU32 badgeBg = IM_COL32(22, 24, 28, 200);
    const float padX = std::round(5.0f * dpi);
    const float padY = std::round(2.0f * dpi);
    const float half = std::round(4.0f * dpi);

    std::uint32_t hoveredZone = 0;
    const ImVec2 mouse = ImGui::GetMousePos();
    if (!creating && ImGui::IsMousePosValid() && !ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow)
        && !ImGui::IsAnyItemActive() && mouse.x >= static_cast<float>(view->rect.x)
        && mouse.x < static_cast<float>(view->rect.x + view->rect.width) && mouse.y >= static_cast<float>(view->rect.y)
        && mouse.y < static_cast<float>(view->rect.y + view->rect.height)) {
        const TagPoint point = ScreenToCanvas(*view, dpi, mouse);
        const double reach = toolActive ? 8.0 / std::max(std::abs(view->viewport.zoomX), 1e-6f) : 0.0;
        hoveredZone = ExportZoneHitTest(canvas.exportZones, point.x, point.y, reach).id;
    }

    const auto drawLabel = [&](ImVec2 anchor, const std::string& text, bool selected) {
        const ImVec2 extent = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, text.c_str());
        const ImVec2 bgMin(std::floor(anchor.x), std::floor(anchor.y - extent.y - (padY * 2.0f) - (2.0f * dpi)));
        const ImVec2 bgMax(std::ceil(bgMin.x + extent.x + (padX * 2.0f)), std::ceil(anchor.y - (2.0f * dpi)));
        drawList->AddRectFilled(bgMin, bgMax, badgeBg, std::round(2.0f * dpi));
        if (selected) {
            drawList->AddRect(bgMin, bgMax, accent, std::round(2.0f * dpi), 1.0f);
        }
        drawList->AddText(font, fontSize, ImVec2(bgMin.x + padX, bgMin.y + padY),
                          selected ? IM_COL32_WHITE : IM_COL32(225, 230, 235, 240), text.c_str());
    };

    const auto drawDashedLine = [&](ImVec2 a, ImVec2 b, ImU32 color, float thickness, float dashLen, float gapLen) {
        const float dx = b.x - a.x;
        const float dy = b.y - a.y;
        const float len = std::hypot(dx, dy);
        if (len < 1e-3f) {
            return;
        }
        const float ux = dx / len;
        const float uy = dy / len;
        for (float d = 0.0f; d < len; d += dashLen + gapLen) {
            const float end = std::min(d + dashLen, len);
            drawList->AddLine(ImVec2(a.x + (ux * d), a.y + (uy * d)), ImVec2(a.x + (ux * end), a.y + (uy * end)), color,
                              thickness);
        }
    };

    const auto drawQuadStyled = [&](ImVec2 q0, ImVec2 q1, ImVec2 q2, ImVec2 q3, ImU32 color, float thickness,
                                    bool dashed) {
        if (!dashed) {
            drawList->AddQuad(q0, q1, q2, q3, color, thickness);
            return;
        }
        const float dash = std::round(6.0f * dpi);
        const float gap = std::round(4.0f * dpi);
        drawDashedLine(q0, q1, color, thickness, dash, gap);
        drawDashedLine(q1, q2, color, thickness, dash, gap);
        drawDashedLine(q2, q3, color, thickness, dash, gap);
        drawDashedLine(q3, q0, color, thickness, dash, gap);
    };

    const auto toScreenAligned = [&](double cx, double cy) noexcept -> ImVec2 {
        const ImVec2 p = CanvasToScreen(*view, dpi, cx, cy);
        return ImVec2(std::round(p.x), std::round(p.y));
    };

    for (const ExportZone& zone : canvas.exportZones) {
        if (uiHidden && !zone.selected) {
            continue;
        }
        const double x0 = static_cast<double>(zone.x);
        const double y0 = static_cast<double>(zone.y);
        const double x1 = x0 + static_cast<double>(zone.width);
        const double y1 = y0 + static_cast<double>(zone.height);
        const ImVec2 p0 = toScreenAligned(x0, y0);
        const ImVec2 p1 = toScreenAligned(x1, y0);
        const ImVec2 p2 = toScreenAligned(x1, y1);
        const ImVec2 p3 = toScreenAligned(x0, y1);
        if (uiHidden) {
            if (!zone.bleed.Empty()) {
                const double bx0 = x0 - std::round(static_cast<double>(zone.bleed.left));
                const double by0 = y0 - std::round(static_cast<double>(zone.bleed.top));
                const double bx1 = x1 + std::round(static_cast<double>(zone.bleed.right));
                const double by1 = y1 + std::round(static_cast<double>(zone.bleed.bottom));
                const ImVec2 bp0 = toScreenAligned(bx0, by0);
                const ImVec2 bp1 = toScreenAligned(bx1, by0);
                const ImVec2 bp2 = toScreenAligned(bx1, by1);
                const ImVec2 bp3 = toScreenAligned(bx0, by1);
                drawQuadStyled(bp0, bp1, bp2, bp3, IM_COL32(235, 95, 115, 75), 1.0f, true);
            }
            drawList->AddQuad(p0, p1, p2, p3, IM_COL32(180, 190, 205, 80), 1.0f);
            continue;
        }
        if (zone.selected && toolActive) {
            drawList->AddQuadFilled(p0, p1, p2, p3,
                                    ImGui::GetColorU32(ImVec4(accentVec.x, accentVec.y, accentVec.z, 0.06f)));
        }
        if (gUiState.preferences.exportZoneGuidesShown) {
            // Outward bleed frame
            if (!zone.bleed.Empty()) {
                const double bx0 = x0 - std::round(static_cast<double>(zone.bleed.left));
                const double by0 = y0 - std::round(static_cast<double>(zone.bleed.top));
                const double bx1 = x1 + std::round(static_cast<double>(zone.bleed.right));
                const double by1 = y1 + std::round(static_cast<double>(zone.bleed.bottom));
                const ImVec2 bp0 = toScreenAligned(bx0, by0);
                const ImVec2 bp1 = toScreenAligned(bx1, by0);
                const ImVec2 bp2 = toScreenAligned(bx1, by1);
                const ImVec2 bp3 = toScreenAligned(bx0, by1);
                const ImU32 bleedColor = IM_COL32(235, 95, 115, 200);
                drawQuadStyled(bp0, bp1, bp2, bp3, bleedColor, 1.0f, true);
            }
            // Inner guides (safe space, inner frame / kihon-waku, etc.)
            for (const ExportZoneGuide& guide : zone.guides) {
                if (!guide.visible) {
                    continue;
                }
                const double gx0 = x0 + std::round(static_cast<double>(guide.insets.left));
                const double gy0 = y0 + std::round(static_cast<double>(guide.insets.top));
                const double gx1 = x1 - std::round(static_cast<double>(guide.insets.right));
                const double gy1 = y1 - std::round(static_cast<double>(guide.insets.bottom));
                if (gx1 <= gx0 || gy1 <= gy0) {
                    continue;
                }
                const ImVec2 gp0 = toScreenAligned(gx0, gy0);
                const ImVec2 gp1 = toScreenAligned(gx1, gy0);
                const ImVec2 gp2 = toScreenAligned(gx1, gy1);
                const ImVec2 gp3 = toScreenAligned(gx0, gy1);
                const ImU32 guideColor =
                    ImGui::GetColorU32(ImVec4(guide.color.r, guide.color.g, guide.color.b, guide.color.a));
                drawQuadStyled(gp0, gp1, gp2, gp3, guideColor, 1.0f, guide.dashed);
            }
        }
        drawList->AddQuad(p0, p1, p2, p3, zone.selected ? accent : frameIdle, 1.0f);
        if (zone.selected || zone.id == hoveredZone) {
            const std::string caption =
                std::format("{}  {}", ExportZoneLabel(zone), ExportZoneDimensionSummary(zone));
            drawLabel(p0, caption, zone.selected);
        }
        if (zone.selected && toolActive) {
            for (int hy = -1; hy <= 1; ++hy) {
                for (int hx = -1; hx <= 1; ++hx) {
                    if (hx == 0 && hy == 0) {
                        continue;
                    }
                    const double cx = x0 + ((static_cast<double>(hx) + 1.0) * 0.5 * static_cast<double>(zone.width));
                    const double cy = y0 + ((static_cast<double>(hy) + 1.0) * 0.5 * static_cast<double>(zone.height));
                    const ImVec2 handle = toScreenAligned(cx, cy);
                    const ImVec2 min(handle.x - half, handle.y - half);
                    const ImVec2 max(handle.x + half, handle.y + half);
                    drawList->AddRectFilled(min, max, IM_COL32_WHITE);
                    drawList->AddRect(min, max, accent, 0.0f, 1.0f);
                }
            }
        }
    }

    if (creating) {
        std::int64_t x = 0;
        std::int64_t y = 0;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        if (ExportZoneFromPoints(drag.startX, drag.startY, drag.currentX, drag.currentY, x, y, width, height)) {
            const double x0 = static_cast<double>(x);
            const double y0 = static_cast<double>(y);
            const double x1 = x0 + static_cast<double>(width);
            const double y1 = y0 + static_cast<double>(height);
            const ImVec2 p0 = toScreenAligned(x0, y0);
            const ImVec2 p1 = toScreenAligned(x1, y0);
            const ImVec2 p2 = toScreenAligned(x1, y1);
            const ImVec2 p3 = toScreenAligned(x0, y1);
            drawList->AddQuadFilled(p0, p1, p2, p3,
                                    ImGui::GetColorU32(ImVec4(accentVec.x, accentVec.y, accentVec.z, 0.12f)));
            drawList->AddQuad(p0, p1, p2, p3, accent, 1.0f);
            drawLabel(p0, std::format("{}x{}", width, height), true);
        }
    }
}

// Guide lines (purple) and symmetry axes (yellow) on `view`'s canvas.
// - Line rulers: shown only when snapped on hover (hidden while drawing), or all shown when the Ruler tool is active.
// - Symmetry axes (axial & radial): always visible in yellow (1px) when active; inactive ones shown dimmed in the Ruler
//   tool. Behind the UI windows.
void RulersOverlay(const CanvasViewState* view, const WindowState& windowState, const ToolsState& tools) noexcept {
    const StrokeState& stroke = gAppState.stroke;
    if (stroke.canvas == view->canvas && !stroke.ended) {
        return;
    }
    const CanvasState& canvas = gAppState.canvases[view->canvas];
    const bool toolActive = ToolCurrent(tools).target == ToolTarget::Ruler;
    const RulerDragState& drag = gAppState.rulerDrag;
    const bool creating = drag.mode == RulerDragMode::Create && drag.view == view->id;
    if (canvas.rulers.empty() && !creating) {
        return;
    }
    ZoneScopedN("RulersOverlay");
    ImDrawList* drawList = ImGui::GetBackgroundDrawList();
    ImFont* font = ImGui::GetFont();
    const float fontSize = ImGui::GetFontSize() * 0.85f;
    const float dpi = windowState.dpiScale;

    constexpr ImU32 kPurpleBright = IM_COL32(200, 120, 255, 127);
    constexpr ImU32 kYellowActive = IM_COL32(250, 204, 21, 127);
    constexpr ImU32 kBadgeBg = IM_COL32(24, 18, 34, 215);

    const double minX = static_cast<double>(view->rect.x);
    const double minY = static_cast<double>(view->rect.y);
    const double maxX = static_cast<double>(view->rect.x + view->rect.width);
    const double maxY = static_cast<double>(view->rect.y + view->rect.height);

    // Highlight the snapped guide ruler on hover (for Paint/Erase Path and Selection Lasso).
    std::uint32_t hoveredSnapRulerId = 0;
    const ToolState& curTool = ToolCurrent(tools);
    const bool snapToolActive =
        (curTool.target == ToolTarget::Layer && curTool.shape == ToolShape::Path)
        || (curTool.target == ToolTarget::Selection && curTool.shape == ToolShape::Lasso);
    if (!toolActive && canvas.rulerSnap && snapToolActive && !AppEyedropperActive()) {
        const ImVec2 mouse = ImGui::GetMousePos();
        if (ImGui::IsMousePosValid() && !ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow)
            && !ImGui::IsAnyItemActive() && mouse.x >= static_cast<float>(view->rect.x)
            && mouse.x < static_cast<float>(view->rect.x + view->rect.width)
            && mouse.y >= static_cast<float>(view->rect.y)
            && mouse.y < static_cast<float>(view->rect.y + view->rect.height)) {
            const TagPoint pt = ScreenToCanvas(*view, dpi, mouse);
            hoveredSnapRulerId = AppRulerSnapForView(view->id, pt.x, pt.y, 0).id;
        }
    }

    const float padX = std::round(5.0f * dpi);
    const float padY = std::round(2.0f * dpi);
    const auto drawBadge = [&](ImVec2 anchor, const std::string& caption, ImU32 borderColor) {
        const ImVec2 extent = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, caption.c_str());
        const ImVec2 bgMin(std::floor(anchor.x + (10.0f * dpi)),
                           std::floor(anchor.y - extent.y - (padY * 2.0f) - (6.0f * dpi)));
        const ImVec2 bgMax(std::ceil(bgMin.x + extent.x + (padX * 2.0f)), std::ceil(anchor.y - (6.0f * dpi)));
        drawList->AddRectFilled(bgMin, bgMax, kBadgeBg, std::round(3.0f * dpi));
        drawList->AddRect(bgMin, bgMax, borderColor, std::round(3.0f * dpi), 1.0f);
        drawList->AddText(font, fontSize, ImVec2(bgMin.x + padX, bgMin.y + padY), IM_COL32_WHITE, caption.c_str());
    };

    const auto colorWithAlpha = [](RulerColor c, std::uint8_t alpha) noexcept -> ImU32 {
        return IM_COL32(c.r, c.g, c.b, alpha);
    };

    const auto drawDashedLine = [&](ImVec2 a, ImVec2 b, ImU32 color, float thickness) {
        const float dx = b.x - a.x;
        const float dy = b.y - a.y;
        const float len = std::hypot(dx, dy);
        if (len <= 0.5f) {
            return;
        }
        const float ux = dx / len;
        const float uy = dy / len;
        const float dashLen = std::max(6.0f * dpi, 4.0f);
        const float gapLen = std::max(4.0f * dpi, 3.0f);
        const float step = dashLen + gapLen;
        for (float d = 0.0f; d < len; d += step) {
            const float end = std::min(d + dashLen, len);
            drawList->AddLine(ImVec2(a.x + (ux * d), a.y + (uy * d)), ImVec2(a.x + (ux * end), a.y + (uy * end)), color,
                              thickness);
        }
    };

    const auto drawLine = [&](const LineRuler& line, ImU32 color, ImU32 handleColor, bool selected, bool showHandles,
                              bool showAngle, ImVec2 angleAnchor, bool dashed = false) {
        const ImVec2 pA = CanvasToScreen(*view, dpi, line.ax, line.ay);
        const ImVec2 pB = CanvasToScreen(*view, dpi, line.bx, line.by);
        double x0 = 0.0;
        double y0 = 0.0;
        double x1 = 0.0;
        double y1 = 0.0;
        if (RulerLineClipToRect(pA.x, pA.y, pB.x, pB.y, minX, minY, maxX, maxY, x0, y0, x1, y1)) {
            const ImVec2 s0(static_cast<float>(x0), static_cast<float>(y0));
            const ImVec2 s1(static_cast<float>(x1), static_cast<float>(y1));
            if (dashed) {
                drawDashedLine(s0, s1, color, 1.0f);
            } else {
                drawList->AddLine(s0, s1, color, 1.0f);
            }
        }
        if (showHandles) {
            const float radius = (selected ? 5.0f : 3.5f) * dpi;
            const ImU32 fill = selected ? IM_COL32_WHITE : handleColor;
            const ImU32 ring = selected ? handleColor : IM_COL32(30, 20, 45, 220);
            for (const ImVec2 pt : {pA, pB}) {
                drawList->AddCircleFilled(pt, radius, fill);
                drawList->AddCircle(pt, radius, ring, 0, 1.0f);
            }
            if (showAngle) {
                drawBadge(angleAnchor, std::format("{:.1f}\xC2\xB0", RulerLineAngleDegrees(line)), handleColor);
            }
        }
    };

    const double invZoom = 1.0 / std::max(static_cast<double>(std::abs(view->viewport.zoomX)), 1e-6);
    const auto drawRadial = [&](const RadialSymmetry& radial, ImU32 color, ImU32 handleColor, bool selected,
                                bool showHandles, bool showBadge) {
        const ImVec2 center = CanvasToScreen(*view, dpi, radial.cx, radial.cy);
        const std::uint32_t count = std::clamp(radial.count, kRadialSymmetryMin, kRadialSymmetryMax);
        const double step = (2.0 * std::numbers::pi) / static_cast<double>(count);
        for (std::uint32_t k = 0; k < count; ++k) {
            const double theta = radial.angle + (static_cast<double>(k) * step);
            const ImVec2 dirPt = CanvasToScreen(*view, dpi, radial.cx + std::cos(theta), radial.cy + std::sin(theta));
            double x0 = 0.0;
            double y0 = 0.0;
            double x1 = 0.0;
            double y1 = 0.0;
            if (RulerRayClipToRect(center.x, center.y, static_cast<double>(dirPt.x - center.x),
                                   static_cast<double>(dirPt.y - center.y), minX, minY, maxX, maxY, x0, y0, x1, y1)) {
                drawDashedLine(ImVec2(static_cast<float>(x0), static_cast<float>(y0)),
                               ImVec2(static_cast<float>(x1), static_cast<float>(y1)), color, 1.0f);
            }
        }
        if (showHandles) {
            const float radius = (selected ? 5.0f : 3.5f) * dpi;
            const ImU32 fill = selected ? IM_COL32_WHITE : handleColor;
            const ImU32 ring = selected ? handleColor : IM_COL32(30, 26, 12, 220);
            drawList->AddCircleFilled(center, radius, fill);
            drawList->AddCircle(center, radius, ring, 0, 1.0f);
            const double handleDist = kRulerRadialHandleDips * invZoom;
            const ImVec2 rotHandle =
                CanvasToScreen(*view, dpi, radial.cx + (std::cos(radial.angle) * handleDist),
                               radial.cy + (std::sin(radial.angle) * handleDist));
            drawList->AddCircleFilled(rotHandle, radius * 0.8f, fill);
            drawList->AddCircle(rotHandle, radius * 0.8f, ring, 0, 1.0f);
            if (showBadge) {
                drawBadge(center, std::format("{}x", count), handleColor);
            }
        }
    };

    for (const Ruler& ruler : canvas.rulers) {
        const RulerColor baseColor = ruler.color.a != 0 ? ruler.color : RulerDefaultColor(ruler.kind);
        if (ruler.kind == RulerKind::Line) {
            const bool isSnapped = ruler.id == hoveredSnapRulerId;
            if (!toolActive && !isSnapped) {
                continue;
            }
            const bool draggingThis =
                drag.mode == RulerDragMode::Handle && drag.rulerId == ruler.id && drag.view == view->id;
            const ImVec2 pA = CanvasToScreen(*view, dpi, ruler.line.ax, ruler.line.ay);
            const ImVec2 pB = CanvasToScreen(*view, dpi, ruler.line.bx, ruler.line.by);
            const ImVec2 anchor = draggingThis && drag.handleIndex == 0 ? pA : pB;
            const ImU32 handleCol = colorWithAlpha(baseColor, 200);
            const ImU32 color = (isSnapped || (ruler.selected && toolActive)) ? colorWithAlpha(baseColor, 127)
                              : (ruler.enabled && canvas.rulerSnap)           ? colorWithAlpha(baseColor, 96)
                                                                              : colorWithAlpha(baseColor, 40);
            drawLine(ruler.line, color, handleCol, ruler.selected, toolActive, ruler.selected || draggingThis, anchor);
        } else if (ruler.kind == RulerKind::SymmetryAxial) {
            const bool active = ruler.enabled && canvas.symmetryEnabled;
            if (!active && !toolActive) {
                continue;
            }
            const bool draggingThis =
                drag.mode == RulerDragMode::Handle && drag.rulerId == ruler.id && drag.view == view->id;
            const ImVec2 pA = CanvasToScreen(*view, dpi, ruler.line.ax, ruler.line.ay);
            const ImVec2 pB = CanvasToScreen(*view, dpi, ruler.line.bx, ruler.line.by);
            const ImVec2 anchor = draggingThis && drag.handleIndex == 0 ? pA : pB;
            const ImU32 lineCol = active ? colorWithAlpha(baseColor, 127) : colorWithAlpha(baseColor, 45);
            drawLine(ruler.line, lineCol, colorWithAlpha(baseColor, 195), ruler.selected, toolActive,
                     ruler.selected || draggingThis, anchor, true);
        } else if (ruler.kind == RulerKind::SymmetryRadial) {
            const bool active = ruler.enabled && canvas.symmetryEnabled;
            if (!active && !toolActive) {
                continue;
            }
            const bool draggingThis =
                drag.mode == RulerDragMode::Handle && drag.rulerId == ruler.id && drag.view == view->id;
            const ImU32 lineCol = active ? colorWithAlpha(baseColor, 127) : colorWithAlpha(baseColor, 45);
            drawRadial(ruler.radial, lineCol, colorWithAlpha(baseColor, 195), ruler.selected, toolActive,
                       ruler.selected || draggingThis);
        } else if (ruler.kind == RulerKind::Perspective) {
            const PerspectiveRuler& rig = ruler.perspective;
            const bool activeRig = ruler.enabled && canvas.rulerSnap;
            if (!toolActive && !activeRig) {
                continue;
            }
            std::array<ImU32, kPerspectiveAxesMax> axisBright{};
            std::array<ImU32, kPerspectiveAxesMax> axisNormal{};
            std::array<ImU32, kPerspectiveAxesMax> axisDim{};
            for (std::uint8_t a = 0; a < kPerspectiveAxesMax; ++a) {
                const RulerColor ac = rig.axes[a].color.a != 0 ? rig.axes[a].color : PerspectiveAxisDefaultColor(a);
                axisBright[a] = colorWithAlpha(ac, 127);
                axisNormal[a] = colorWithAlpha(ac, 96);
                axisDim[a] = colorWithAlpha(ac, 38);
            }
            constexpr std::array<const char*, kPerspectiveAxesMax> kAxisLabels = {"X", "Y", "Z"};
            const ImU32 horizonBright = colorWithAlpha(baseColor, 120);
            const ImU32 horizonActive = colorWithAlpha(baseColor, 88);
            const ImU32 horizonMuted = colorWithAlpha(baseColor, 40);

            // 1. Horizon line (full viewport when selected, +/-100 px around the rig's horizon center when unselected).
            const LineRuler horizon = PerspectiveHorizonLine(rig);
            const ImVec2 hA = CanvasToScreen(*view, dpi, horizon.ax, horizon.ay);
            const ImVec2 hB = CanvasToScreen(*view, dpi, horizon.bx, horizon.by);
            const ImU32 hCol = toolActive ? (ruler.selected ? horizonBright : horizonActive) : horizonMuted;
            if (ruler.selected) {
                double hx0 = 0.0;
                double hy0 = 0.0;
                double hx1 = 0.0;
                double hy1 = 0.0;
                if (RulerLineClipToRect(hA.x, hA.y, hB.x, hB.y, minX, minY, maxX, maxY, hx0, hy0, hx1, hy1)) {
                    drawList->AddLine(ImVec2(static_cast<float>(hx0), static_cast<float>(hy0)),
                                      ImVec2(static_cast<float>(hx1), static_cast<float>(hy1)), hCol, 1.0f);
                }
            } else {
                const float dx = hB.x - hA.x;
                const float dy = hB.y - hA.y;
                const float len = std::hypot(dx, dy);
                if (len > 1e-4f) {
                    const float ux = dx / len;
                    const float uy = dy / len;
                    const ImVec2 center = CanvasToScreen(*view, dpi, rig.centerX, rig.centerY);
                    const float proj = ((center.x - hA.x) * ux) + ((center.y - hA.y) * uy);
                    const float mx = hA.x + (ux * proj);
                    const float my = hA.y + (uy * proj);
                    const float halfLen = 100.0f * dpi;
                    drawList->AddLine(ImVec2(mx - (ux * halfLen), my - (uy * halfLen)),
                                      ImVec2(mx + (ux * halfLen), my + (uy * halfLen)), hCol, 1.0f);
                }
            }

            // 2. Taut-string knot: auto-follows cursor on hover.
            bool hasKnot = false;
            double knotX = rig.centerX;
            double knotY = rig.centerY;
            if (AppActivePerspectiveRuler(canvas) == &ruler && drag.mode == RulerDragMode::None
                && !AppEyedropperActive()) {
                const ImVec2 mouse = ImGui::GetMousePos();
                if (ImGui::IsMousePosValid() && !ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow)
                    && !ImGui::IsAnyItemActive() && mouse.x >= static_cast<float>(view->rect.x)
                    && mouse.x < static_cast<float>(view->rect.x + view->rect.width)
                    && mouse.y >= static_cast<float>(view->rect.y)
                    && mouse.y < static_cast<float>(view->rect.y + view->rect.height)) {
                    const TagPoint pt = ScreenToCanvas(*view, dpi, mouse);
                    knotX = pt.x;
                    knotY = pt.y;
                    hasKnot = true;
                }
            }

            if (hasKnot) {
                const bool boxSelectPlane = curTool.target == ToolTarget::Selection && curTool.shape == ToolShape::Box
                                         && canvas.selectionPlane != PerspectivePlane::None;
                const std::uint8_t lockedAxis =
                    (!boxSelectPlane && rig.selectedAxis != 0 && rig.selectedAxis <= kPerspectiveAxesMax)
                        ? static_cast<std::uint8_t>(rig.selectedAxis - 1)
                        : kPerspectiveAxisNone;
                const auto axisInSelectPlane = [&](std::uint8_t a) noexcept -> bool {
                    switch (canvas.selectionPlane) {
                        case PerspectivePlane::XY:
                            return a == 0 || a == 1;
                        case PerspectivePlane::XZ:
                            return a == 0 || a == 2;
                        case PerspectivePlane::YZ:
                            return a == 1 || a == 2;
                        case PerspectivePlane::None:
                        case PerspectivePlane::Count_:
                            return false;
                    }
                    return false;
                };
                const ImVec2 knotScreen = CanvasToScreen(*view, dpi, knotX, knotY);
                std::vector<PerspectiveGuideSegment> segments;
                std::vector<ImVec2> screenPts;
                for (std::uint8_t a = 0; a < kPerspectiveAxesMax; ++a) {
                    if (!rig.axes[a].enabled) {
                        continue;
                    }
                    const bool isLocked = boxSelectPlane ? axisInSelectPlane(a) : (lockedAxis == a);
                    const bool anyLocked = boxSelectPlane || lockedAxis != kPerspectiveAxisNone;
                    const float armScreen = (!anyLocked ? 40.0f : isLocked ? 64.0f : 28.0f) * dpi;
                    const double armCanvas = (static_cast<double>(armScreen) / static_cast<double>(dpi)) * invZoom;
                    PerspectiveEvaluateCurve(rig, a, knotX, knotY, knotX - armCanvas, knotY - armCanvas,
                                             knotX + armCanvas, knotY + armCanvas, segments);
                    const ImU32 lineCol = !anyLocked ? axisNormal[a] : isLocked ? axisBright[a] : axisDim[a];
                    const float thickness = isLocked ? 1.5f : 1.0f;
                    for (const PerspectiveGuideSegment& seg : segments) {
                        if (seg.points.size() < 2) {
                            continue;
                        }
                        if (seg.points.size() == 2) {
                            // Trim linear segment to an exact symmetric radius around the cursor knot.
                            const ImVec2 p0 = CanvasToScreen(*view, dpi, seg.points[0].x, seg.points[0].y);
                            const ImVec2 p1 = CanvasToScreen(*view, dpi, seg.points[1].x, seg.points[1].y);
                            const float dx = p1.x - p0.x;
                            const float dy = p1.y - p0.y;
                            const float len = std::hypot(dx, dy);
                            if (len > 1e-4f) {
                                const float ux = dx / len;
                                const float uy = dy / len;
                                drawList->AddLine(
                                    ImVec2(knotScreen.x - (ux * armScreen), knotScreen.y - (uy * armScreen)),
                                    ImVec2(knotScreen.x + (ux * armScreen), knotScreen.y + (uy * armScreen)), lineCol,
                                    thickness);
                            }
                            continue;
                        }
                        // Clip the curved polyline cleanly to the disk of radius `armScreen` around `knotScreen`.
                        const auto clipCircle = [&](ImVec2 aPt, ImVec2 bPt, ImVec2& outPt, bool takeFirst) noexcept {
                            const float dx = bPt.x - aPt.x;
                            const float dy = bPt.y - aPt.y;
                            const float fx = aPt.x - knotScreen.x;
                            const float fy = aPt.y - knotScreen.y;
                            const float qa = (dx * dx) + (dy * dy);
                            if (qa < 1e-8f) {
                                outPt = aPt;
                                return;
                            }
                            const float qb = 2.0f * ((fx * dx) + (fy * dy));
                            const float qc = ((fx * fx) + (fy * fy)) - (armScreen * armScreen);
                            const float disc = std::max(0.0f, (qb * qb) - (4.0f * qa * qc));
                            const float sd = std::sqrt(disc);
                            const float t =
                                std::clamp(takeFirst ? ((-qb - sd) / (2.0f * qa)) : ((-qb + sd) / (2.0f * qa)), 0.0f,
                                           1.0f);
                            outPt = ImVec2(aPt.x + (t * dx), aPt.y + (t * dy));
                        };
                        screenPts.clear();
                        screenPts.reserve(seg.points.size() + 2);
                        bool prevIn = false;
                        ImVec2 prevSp{};
                        for (std::size_t pi = 0; pi < seg.points.size(); ++pi) {
                            const ImVec2 sp = CanvasToScreen(*view, dpi, seg.points[pi].x, seg.points[pi].y);
                            const bool in = std::hypot(sp.x - knotScreen.x, sp.y - knotScreen.y) <= armScreen;
                            if (pi == 0) {
                                if (in) {
                                    screenPts.push_back(sp);
                                }
                            } else if (in && prevIn) {
                                screenPts.push_back(sp);
                            } else if (in && !prevIn) {
                                ImVec2 entry{};
                                clipCircle(prevSp, sp, entry, true);
                                screenPts.push_back(entry);
                                screenPts.push_back(sp);
                            } else if (!in && prevIn) {
                                ImVec2 exitPt{};
                                clipCircle(prevSp, sp, exitPt, false);
                                screenPts.push_back(exitPt);
                                if (screenPts.size() >= 2) {
                                    drawList->AddPolyline(screenPts.data(), static_cast<int>(screenPts.size()), lineCol,
                                                          thickness, ImDrawFlags_None);
                                }
                                screenPts.clear();
                            }
                            prevSp = sp;
                            prevIn = in;
                        }
                        if (screenPts.size() >= 2) {
                            drawList->AddPolyline(screenPts.data(), static_cast<int>(screenPts.size()), lineCol,
                                                  thickness, ImDrawFlags_None);
                        }
                    }
                }
                const ImU32 knotCol = lockedAxis < kPerspectiveAxesMax ? axisBright[lockedAxis] : horizonBright;
                drawList->AddCircle(knotScreen, 3.5f * dpi, knotCol, 0, 1.0f);
                if (boxSelectPlane) {
                    const char* planeLabel = canvas.selectionPlane == PerspectivePlane::XY ? "XY"
                                           : canvas.selectionPlane == PerspectivePlane::XZ ? "XZ"
                                                                                           : "YZ";
                    drawBadge(knotScreen, planeLabel, horizonBright);
                } else if (lockedAxis < kPerspectiveAxesMax) {
                    drawBadge(knotScreen, kAxisLabels[lockedAxis], axisBright[lockedAxis]);
                }
            }

            // 3. Vanishing point markers (displays finite VPs in linear mode and opposite VPs in gradual/full fisheye).
            std::vector<PerspectivePoint> axisVps;
            for (std::uint8_t a = 0; a < kPerspectiveAxesMax; ++a) {
                PerspectiveCollectVps(rig, a, axisVps);
                for (const PerspectivePoint& vpCanvas : axisVps) {
                    const ImVec2 vp = CanvasToScreen(*view, dpi, vpCanvas.x, vpCanvas.y);
                    if (vp.x < minX - 32.0 || vp.x > maxX + 32.0 || vp.y < minY - 32.0 || vp.y > maxY + 32.0) {
                        continue;
                    }
                    const float r = (toolActive ? 5.5f : 4.0f) * dpi;
                    const float arm = r + (3.5f * dpi);
                    const ImU32 col = toolActive ? axisBright[a] : axisNormal[a];
                    drawList->AddLine(ImVec2(vp.x - arm, vp.y), ImVec2(vp.x + arm, vp.y), col, 1.0f);
                    drawList->AddLine(ImVec2(vp.x, vp.y - arm), ImVec2(vp.x, vp.y + arm), col, 1.0f);
                    drawList->AddCircleFilled(vp, r * 0.65f, toolActive && ruler.selected ? IM_COL32_WHITE : col);
                    drawList->AddCircle(vp, r * 0.65f, col, 0, 1.0f);
                    if (toolActive) {
                        drawBadge(vp, kAxisLabels[a], axisBright[a]);
                    }
                }
            }

            // 4. Edit handles in Ruler tool: rig center + two converging guide legs per axis when selected.
            if (toolActive) {
                const ImVec2 center = CanvasToScreen(*view, dpi, rig.centerX, rig.centerY);
                const float cr = (ruler.selected ? 5.0f : 3.5f) * dpi;
                drawList->AddCircleFilled(center, cr, ruler.selected ? IM_COL32_WHITE : horizonActive);
                drawList->AddCircle(center, cr, horizonBright, 0, 1.0f);
                if (ruler.selected) {
                    // 3D axial preview grid (X, Y, Z) with foreshortening-aware opacity fade so lines that bunch
                    // together near the horizon or vanishing points fade out cleanly.
                    if (rig.gridDensity > 1e-3) {
                        const TagPoint c00 = ScreenToCanvas(*view, dpi, ImVec2(static_cast<float>(minX), static_cast<float>(minY)));
                        const TagPoint c10 = ScreenToCanvas(*view, dpi, ImVec2(static_cast<float>(maxX), static_cast<float>(minY)));
                        const TagPoint c11 = ScreenToCanvas(*view, dpi, ImVec2(static_cast<float>(maxX), static_cast<float>(maxY)));
                        const TagPoint c01 = ScreenToCanvas(*view, dpi, ImVec2(static_cast<float>(minX), static_cast<float>(maxY)));
                        const double cMinX = std::min({c00.x, c10.x, c01.x, c11.x});
                        const double cMaxX = std::max({c00.x, c10.x, c01.x, c11.x});
                        const double cMinY = std::min({c00.y, c10.y, c01.y, c11.y});
                        const double cMaxY = std::max({c00.y, c10.y, c01.y, c11.y});
                        const double canvasToDips = std::max(static_cast<double>(std::abs(view->viewport.zoomX)), 1e-6);
                        std::vector<PerspectiveGridSegment> gridSegs;
                        PerspectiveBuildAxialGrid(rig, cMinX, cMinY, cMaxX, cMaxY, canvasToDips, gridSegs);
                        std::array<RulerColor, kPerspectiveAxesMax> axisBaseColors{};
                        for (std::uint8_t a = 0; a < kPerspectiveAxesMax; ++a) {
                            axisBaseColors[a] =
                                rig.axes[a].color.a != 0 ? rig.axes[a].color : PerspectiveAxisDefaultColor(a);
                        }
                        for (const PerspectiveGridSegment& seg : gridSegs) {
                            const auto alpha =
                                static_cast<std::uint8_t>(std::clamp(std::lround(seg.opacity * 64.0f), 0l, 127l));
                            if (alpha == 0) {
                                continue;
                            }
                            const ImVec2 s0 = CanvasToScreen(*view, dpi, seg.x0, seg.y0);
                            const ImVec2 s1 = CanvasToScreen(*view, dpi, seg.x1, seg.y1);
                            drawList->AddLine(s0, s1, colorWithAlpha(axisBaseColors[seg.axis], alpha), 1.0f);
                        }
                    }

                    const float hr = 4.0f * dpi;
                    for (std::uint8_t a = 0; a < kPerspectiveAxesMax; ++a) {
                        const PerspectiveAxis& axis = rig.axes[a];
                        if (!axis.enabled) {
                            continue;
                        }
                        for (const LineRuler& leg : {axis.guideA, axis.guideB}) {
                            const ImVec2 pA = CanvasToScreen(*view, dpi, leg.ax, leg.ay);
                            const ImVec2 pB = CanvasToScreen(*view, dpi, leg.bx, leg.by);
                            double lx0 = 0.0;
                            double ly0 = 0.0;
                            double lx1 = 0.0;
                            double ly1 = 0.0;
                            if (RulerLineClipToRect(pA.x, pA.y, pB.x, pB.y, minX, minY, maxX, maxY, lx0, ly0, lx1,
                                                    ly1)) {
                                drawList->AddLine(ImVec2(static_cast<float>(lx0), static_cast<float>(ly0)),
                                                  ImVec2(static_cast<float>(lx1), static_cast<float>(ly1)), axisDim[a],
                                                  1.0f);
                            }
                            drawList->AddLine(pA, pB, axisBright[a], 1.5f);
                            for (const ImVec2 pt : {pA, pB}) {
                                drawList->AddCircleFilled(pt, hr, IM_COL32_WHITE);
                                drawList->AddCircle(pt, hr, axisBright[a], 0, 1.0f);
                            }
                        }
                    }
                }
            }
        }
    }

    if (creating) {
        const ToolState& tool = ToolCurrent(tools);
        if (tool.rulerKind == RulerKind::Perspective) {
            const ImVec2 center = CanvasToScreen(*view, dpi, drag.startX, drag.startY);
            drawList->AddCircleFilled(center, 5.0f * dpi, IM_COL32_WHITE);
            drawList->AddCircle(center, 5.0f * dpi, kPurpleBright, 0, 1.0f);
        } else if (tool.rulerKind == RulerKind::SymmetryRadial) {
            const double dist = std::hypot(drag.currentX - drag.startX, drag.currentY - drag.startY);
            const double angle =
                dist * std::abs(view->viewport.zoomX) >= 3.0
                    ? std::atan2(drag.currentY - drag.startY, drag.currentX - drag.startX)
                    : 0.0;
            const RadialSymmetry preview{
                .cx = drag.startX, .cy = drag.startY, .angle = angle, .count = tool.radialCount};
            drawRadial(preview, kYellowActive, kYellowActive, true, true, true);
        } else {
            const bool isSym = tool.rulerKind == RulerKind::SymmetryAxial;
            const LineRuler preview{.ax = drag.startX, .ay = drag.startY, .bx = drag.currentX, .by = drag.currentY};
            const ImVec2 pB = CanvasToScreen(*view, dpi, preview.bx, preview.by);
            drawLine(preview, isSym ? kYellowActive : kPurpleBright, isSym ? kYellowActive : kPurpleBright, true, true,
                     true, pB, isSym);
        }
    }
}

// The box of the selection's transform and its handles over its view, behind the UI windows.
void TransformOverlay(Window window, const WindowState& windowState) noexcept {
    const auto box = AppTransformBox(window);
    if (!box) {
        return;
    }
    ZoneScopedN("TransformOverlay");
    const CanvasViewState* view = &gAppState.canvasViews[box->view];
    const SelectionBounds& source = box->source;
    const auto at = [&](double handleX, double handleY) {
        const double x = ((source.minX + source.maxX) * 0.5) + (handleX * (source.maxX - source.minX) * 0.5);
        const double y = ((source.minY + source.maxY) * 0.5) + (handleY * (source.maxY - source.minY) * 0.5);
        const StrokeTransformPoint to = StrokeTransformApply(box->transform, x, y);
        return CanvasToScreen(*view, windowState.dpiScale, to.x, to.y);
    };
    ImDrawList* drawList = ImGui::GetBackgroundDrawList();
    // An accent rather than white or black, so it shows over light and dark paint alike.
    const ImU32 accent = ImGui::GetColorU32(ImGuiCol_CheckMark);
    const float dpi = windowState.dpiScale;
    const float half = std::round(4.0f * dpi);
    ImVec2 topMid = at(0.0, -1.0);

    if (box->warp.active) {
        std::array<ImVec2, 16> spts{};
        for (std::size_t i = 0; i < 16; ++i) {
            spts[i] = CanvasToScreen(*view, dpi, box->warp.pts[i].x, box->warp.pts[i].y);
        }
        const StrokeTransformPoint topMidPt = StrokeBezierWarpEval(box->warp, 0.5, 0.0);
        topMid = CanvasToScreen(*view, dpi, topMidPt.x, topMidPt.y);

        // Subtle 3x3 interior mesh lines showing surface curvature.
        const ImVec4 accVec = ImGui::GetStyleColorVec4(ImGuiCol_CheckMark);
        const ImU32 meshCol = ImGui::GetColorU32(ImVec4(accVec.x, accVec.y, accVec.z, 0.35f));
        const ImU32 stemCol = ImGui::GetColorU32(ImVec4(accVec.x, accVec.y, accVec.z, 0.65f));
        constexpr int kWarpCurveSamples = 20;
        std::array<ImVec2, kWarpCurveSamples + 1> curvePts{};
        for (const double tFixed : {1.0 / 3.0, 2.0 / 3.0}) {
            for (int s = 0; s <= kWarpCurveSamples; ++s) {
                const double t = static_cast<double>(s) / static_cast<double>(kWarpCurveSamples);
                const StrokeTransformPoint p = StrokeBezierWarpEval(box->warp, t, tFixed);
                curvePts[static_cast<std::size_t>(s)] = CanvasToScreen(*view, dpi, p.x, p.y);
            }
            drawList->AddPolyline(curvePts.data(), kWarpCurveSamples + 1, meshCol, 1.0f, ImDrawFlags_None);
            for (int s = 0; s <= kWarpCurveSamples; ++s) {
                const double t = static_cast<double>(s) / static_cast<double>(kWarpCurveSamples);
                const StrokeTransformPoint p = StrokeBezierWarpEval(box->warp, tFixed, t);
                curvePts[static_cast<std::size_t>(s)] = CanvasToScreen(*view, dpi, p.x, p.y);
            }
            drawList->AddPolyline(curvePts.data(), kWarpCurveSamples + 1, meshCol, 1.0f, ImDrawFlags_None);
        }

        // Four outer cubic Bezier boundaries.
        drawList->AddBezierCubic(spts[0], spts[1], spts[2], spts[3], accent, 1.5f);
        drawList->AddBezierCubic(spts[3], spts[7], spts[11], spts[15], accent, 1.5f);
        drawList->AddBezierCubic(spts[15], spts[14], spts[13], spts[12], accent, 1.5f);
        drawList->AddBezierCubic(spts[12], spts[8], spts[4], spts[0], accent, 1.5f);

        // Corner-to-tangent handle stems.
        constexpr std::array<std::pair<std::size_t, std::size_t>, 8> kStems = {
            {{0, 1}, {0, 4}, {3, 2}, {3, 7}, {12, 8}, {12, 13}, {15, 11}, {15, 14}}};
        for (const auto& [a, b] : kStems) {
            drawList->AddLine(spts[a], spts[b], stemCol, 1.0f);
        }

        // Interior control points (small circles), edge tangent handles (circles), and corners (squares).
        constexpr std::array<std::size_t, 4> kInterior = {5, 6, 9, 10};
        for (const std::size_t idx : kInterior) {
            drawList->AddCircleFilled(spts[idx], half * 0.75f, IM_COL32_WHITE);
            drawList->AddCircle(spts[idx], half * 0.75f, stemCol, 0, 1.0f);
        }
        constexpr std::array<std::size_t, 8> kEdgeHandles = {1, 2, 4, 7, 8, 11, 13, 14};
        for (const std::size_t idx : kEdgeHandles) {
            drawList->AddCircleFilled(spts[idx], half * 0.9f, IM_COL32_WHITE);
            drawList->AddCircle(spts[idx], half * 0.9f, accent, 0, 1.0f);
        }
        constexpr std::array<std::size_t, 4> kCorners = {0, 3, 12, 15};
        for (const std::size_t idx : kCorners) {
            const ImVec2 min(spts[idx].x - half, spts[idx].y - half);
            const ImVec2 max(spts[idx].x + half, spts[idx].y + half);
            drawList->AddRectFilled(min, max, IM_COL32_WHITE);
            drawList->AddRect(min, max, accent, 0.0f, 1.0f);
        }
    } else if (box->cageWarp.active) {
        std::array<ImVec2, 16> spts{};
        for (std::size_t i = 0; i < 16; ++i) {
            spts[i] = CanvasToScreen(*view, dpi, box->cageWarp.pts[i].x, box->cageWarp.pts[i].y);
        }
        const StrokeTransformPoint topMidPt = StrokeBezierWarpEval(box->cageWarp, 0.5, 0.0);
        topMid = CanvasToScreen(*view, dpi, topMidPt.x, topMidPt.y);

        // Four curved cubic Bezier boundaries following the fisheye perspective rails.
        drawList->AddBezierCubic(spts[0], spts[1], spts[2], spts[3], accent, 1.0f);
        drawList->AddBezierCubic(spts[3], spts[7], spts[11], spts[15], accent, 1.0f);
        drawList->AddBezierCubic(spts[15], spts[14], spts[13], spts[12], accent, 1.0f);
        drawList->AddBezierCubic(spts[12], spts[8], spts[4], spts[0], accent, 1.0f);

        for (int y = -1; y <= 1; ++y) {
            for (int x = -1; x <= 1; ++x) {
                if (x == 0 && y == 0) {
                    continue;
                }
                const StrokeTransformPoint wp = StrokeBezierWarpEval(
                    box->cageWarp, (static_cast<double>(x) + 1.0) * 0.5, (static_cast<double>(y) + 1.0) * 0.5);
                const ImVec2 handle = CanvasToScreen(*view, dpi, wp.x, wp.y);
                const ImVec2 min(handle.x - half, handle.y - half);
                const ImVec2 max(handle.x + half, handle.y + half);
                drawList->AddRectFilled(min, max, IM_COL32_WHITE);
                drawList->AddRect(min, max, accent, 0.0f, 1.0f);
            }
        }
    } else {
        drawList->AddQuad(at(-1.0, -1.0), at(1.0, -1.0), at(1.0, 1.0), at(-1.0, 1.0), accent, 1.0f);
        for (int y = -1; y <= 1; ++y) {
            for (int x = -1; x <= 1; ++x) {
                if (x == 0 && y == 0) {
                    continue;
                }
                const ImVec2 handle = at(x, y);
                const ImVec2 min(handle.x - half, handle.y - half);
                const ImVec2 max(handle.x + half, handle.y + half);
                drawList->AddRectFilled(min, max, IM_COL32_WHITE);
                drawList->AddRect(min, max, accent, 0.0f, 1.0f);
            }
        }
    }

    if (AppTransforming()) {
        constexpr std::array<const char*, std::to_underlying(PerspectivePlane::Count_)> kPlaneLabels = {
            "2D",
            "XY",
            "XZ",
            "YZ",
        };
        ImFont* font = ImGui::GetFont();
        const float fontSize = ImGui::GetFontSize() * 0.85f;
        const float pillW = std::round(38.0f * dpi);
        const float warpW = std::round(44.0f * dpi);
        const float gapW = std::round(6.0f * dpi);
        const float pillH = std::round(20.0f * dpi);
        const float rounding = std::round(4.0f * dpi);
        const float totalW = box->hasPerspective ? (pillW + gapW + warpW) : warpW;
        const float posX = std::clamp(std::floor(topMid.x - (totalW * 0.5f)), static_cast<float>(view->rect.x) + 8.0f,
                                      static_cast<float>(view->rect.x + view->rect.width) - totalW - 8.0f);
        const float posY = std::clamp(std::floor(topMid.y - pillH - (14.0f * dpi)),
                                      static_cast<float>(view->rect.y) + 8.0f,
                                      static_cast<float>(view->rect.y + view->rect.height) - pillH - 8.0f);

        static bool sLadderActive = false;
        static float sLadderAnchorY = 0.0f;
        static float sLadderWinX = 0.0f;
        static float sLadderWinY = 0.0f;
        static int sLadderStartIdx = 0;
        static bool sLadderDragged = false;

        // Keep the widget anchored at its starting position while actively dragging the ladder pill.
        const float winX = sLadderActive ? sLadderWinX : posX;
        const float winY = sLadderActive ? sLadderWinY : posY;

        PerspectivePlane nextPlane = box->plane;
        bool toggleWarp = false;

        ImGui::SetNextWindowPos(ImVec2(winX, winY), ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
        constexpr ImGuiWindowFlags kLadderWinFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize
                                                   | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing
                                                   | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove
                                                   | ImGuiWindowFlags_NoBackground;
        if (ImGui::Begin("##TransformPlaneLadder", nullptr, kLadderWinFlags)) {
            ImDrawList* winDraw = ImGui::GetWindowDrawList();
            ImDrawList* fgDraw = ImGui::GetForegroundDrawList();
            const ImU32 bgCol = IM_COL32(24, 18, 34, 225);
            const ImU32 hoverBg = IM_COL32(42, 32, 58, 240);
            const ImU32 borderIdle = IM_COL32(130, 120, 155, 180);

            if (box->hasPerspective) {
                const ImVec2 p0 = ImGui::GetCursorScreenPos();
                const ImVec2 p1(p0.x + pillW, p0.y + pillH);
                ImGui::InvisibleButton("##planePill", ImVec2(pillW, pillH));
                const bool hovered = ImGui::IsItemHovered();
                const bool active = ImGui::IsItemActive();

                if (ImGui::IsItemActivated()) {
                    sLadderActive = true;
                    sLadderAnchorY = ImGui::GetIO().MousePos.y;
                    sLadderWinX = posX;
                    sLadderWinY = posY;
                    sLadderStartIdx = std::to_underlying(box->plane);
                    sLadderDragged = false;
                }
                if (active && sLadderActive) {
                    const float rowH = pillH + std::round(2.0f * dpi);
                    const float dy = ImGui::GetIO().MousePos.y - sLadderAnchorY;
                    const int delta = static_cast<int>(std::round(dy / rowH));
                    if (delta != 0 || std::abs(dy) > 4.0f * dpi) {
                        sLadderDragged = true;
                    }
                    constexpr int kMaxIdx = static_cast<int>(PerspectivePlane::Count_) - 1;
                    const int picked = std::clamp(sLadderStartIdx + delta, 0, kMaxIdx);
                    nextPlane = static_cast<PerspectivePlane>(picked);

                    const float pad = std::round(3.0f * dpi);
                    const float ladderTop = p0.y - (static_cast<float>(sLadderStartIdx) * rowH) - pad;
                    const float ladderBottom =
                        ladderTop + (static_cast<float>(kPlaneLabels.size()) * rowH) + (pad * 2.0f) - (2.0f * dpi);
                    fgDraw->AddRectFilled(ImVec2(p0.x - pad, ladderTop), ImVec2(p1.x + pad, ladderBottom),
                                          IM_COL32(18, 14, 26, 245), rounding + (1.0f * dpi));
                    fgDraw->AddRect(ImVec2(p0.x - pad, ladderTop), ImVec2(p1.x + pad, ladderBottom), accent,
                                    rounding + (1.0f * dpi), 1.0f);
                    for (int i = 0; i < static_cast<int>(kPlaneLabels.size()); ++i) {
                        const float ry0 = p0.y + (static_cast<float>(i - sLadderStartIdx) * rowH);
                        const float ry1 = ry0 + pillH;
                        if (i == picked) {
                            fgDraw->AddRectFilled(ImVec2(p0.x, ry0), ImVec2(p1.x, ry1), accent, rounding);
                        }
                        const char* lbl = kPlaneLabels[static_cast<std::size_t>(i)];
                        const ImVec2 ext = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, lbl);
                        fgDraw->AddText(font, fontSize,
                                        ImVec2(std::floor(p0.x + ((pillW - ext.x) * 0.5f)),
                                               std::floor(ry0 + ((pillH - ext.y) * 0.5f))),
                                        IM_COL32_WHITE, lbl);
                    }
                } else {
                    if (ImGui::IsItemDeactivated() && sLadderActive) {
                        if (!sLadderDragged) {
                            constexpr int kCount = static_cast<int>(PerspectivePlane::Count_);
                            nextPlane = static_cast<PerspectivePlane>((std::to_underlying(box->plane) + 1) % kCount);
                        }
                        sLadderActive = false;
                    }
                    if (hovered) {
                        const float wheel = ImGui::GetIO().MouseWheel;
                        if (std::abs(wheel) > 0.0f) {
                            constexpr int kCount = static_cast<int>(PerspectivePlane::Count_);
                            const int step = wheel > 0.0f ? -1 : 1;
                            nextPlane = static_cast<PerspectivePlane>((std::to_underlying(box->plane) + step + kCount)
                                                                      % kCount);
                        }
                    }
                    const ImU32 fill = hovered ? hoverBg : bgCol;
                    const ImU32 border =
                        (hovered || (!box->warp.active && box->plane != PerspectivePlane::None)) ? accent : borderIdle;
                    winDraw->AddRectFilled(p0, p1, fill, rounding);
                    winDraw->AddRect(p0, p1, border, rounding, 1.0f);
                    const char* lbl = kPlaneLabels[std::to_underlying(box->plane)];
                    const ImVec2 ext = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, lbl);
                    winDraw->AddText(font, fontSize,
                                     ImVec2(std::floor(p0.x + ((pillW - ext.x) * 0.5f)),
                                            std::floor(p0.y + ((pillH - ext.y) * 0.5f))),
                                     IM_COL32_WHITE, lbl);
                }
                ImGui::SameLine(0.0f, gapW);
            }

            // Bezier Warp toggle pill (also toggled with `W` in Transform mode).
            const ImVec2 w0 = ImGui::GetCursorScreenPos();
            const ImVec2 w1(w0.x + warpW, w0.y + pillH);
            if (ImGui::InvisibleButton("##warpPill", ImVec2(warpW, pillH))) {
                toggleWarp = true;
            }
            const bool warpHovered = ImGui::IsItemHovered();
            const ImU32 warpFill = box->warp.active ? accent : (warpHovered ? hoverBg : bgCol);
            const ImU32 warpBorder = (box->warp.active || warpHovered) ? accent : borderIdle;
            winDraw->AddRectFilled(w0, w1, warpFill, rounding);
            winDraw->AddRect(w0, w1, warpBorder, rounding, 1.0f);
            const char* warpLbl = "Warp";
            const ImVec2 warpExt = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, warpLbl);
            winDraw->AddText(font, fontSize,
                             ImVec2(std::floor(w0.x + ((warpW - warpExt.x) * 0.5f)),
                                    std::floor(w0.y + ((pillH - warpExt.y) * 0.5f))),
                             IM_COL32_WHITE, warpLbl);
        }
        ImGui::End();
        ImGui::PopStyleVar(2);

        if (toggleWarp) {
            AppTransformToggleWarp(window);
        } else if (box->hasPerspective && nextPlane != box->plane) {
            AppTransformSetPlane(window, nextPlane);
        }
    }
}

// One row along the bottom right, as a status bar, left to right: the key sequence in progress, the current tool with
// its blend mode or selection operation, the current color, the active layer's name, blend mode and opacity with how
// many more are selected, the selection's size or the transform in progress, the document's unsaved mark and file
// size, the view's position, zoom and rotation, then its step in the navigation history. Faint so it never draws the
// eye, behind the UI windows and shown with them hidden too. Without a canvas, only the keys, tool and color.
void StateOverlay(const WindowState& windowState, const CanvasViewState* view, const CanvasState* canvas,
                  const ToolsState& tools) noexcept {
    ZoneScopedN("StateOverlay");
    constexpr std::size_t kNavigation = 0;
    constexpr std::size_t kView = 1;
    constexpr std::size_t kDocument = 2;
    constexpr std::size_t kSelection = 3;
    constexpr std::size_t kLayer = 4;
    constexpr std::size_t kColor = 5;
    constexpr std::size_t kTool = 6;
    constexpr std::size_t kKeys = 7;
    std::array<std::array<char, 128>, 8> lines{};
    if (const KeymapState& keymap = gAppState.keymap; keymap.pendingLength > 0) {
        std::string keys;
        for (std::uint8_t i = 0; i < keymap.pendingLength; ++i) {
            keys += KeyChordKeys(keymap.pending[i]);
            keys += ", ";
        }
        keys += "...";
        std::format_to_n(lines[kKeys].data(), lines[kKeys].size() - 1, "{}", keys);
    }
    if (canvas) {
        // Never saved, only the mark: no file to measure.
        if (canvas->file.env) {
            const double mib = static_cast<double>(CanvasFileSizeGet(canvas->file).used) / (1024.0 * 1024.0);
            std::format_to_n(lines[kDocument].data(), lines[kDocument].size() - 1, "{}{:.1f} MiB",
                             canvas->modified ? "* " : "", mib);
        } else if (canvas->modified) {
            lines[kDocument][0] = '*';
        }
        if (AppTransforming() && gAppState.stroke.canvas == canvas->id) {
            const TransformParams& params = gAppState.transform.params;
            std::format_to_n(lines[kSelection].data(), lines[kSelection].size() - 1,
                             "{:+.0f}, {:+.0f} {:.1f}% × {:.1f}% {:.1f}°", params.offsetX, params.offsetY,
                             params.scaleX * 100.0, params.scaleY * 100.0, params.rotation * 180.0 / std::numbers::pi);
        } else if (const SelectionBounds& bounds = canvas->selectionBounds; !SelectionEmpty(bounds)) {
            std::format_to_n(lines[kSelection].data(), lines[kSelection].size() - 1, "{:.0f} × {:.0f}",
                             bounds.maxX - bounds.minX, bounds.maxY - bounds.minY);
        }
    }
    if (view) {
        if (const std::size_t steps = view->viewportUndo.size() + view->viewportRedo.size() + 1; steps > 1) {
            std::format_to_n(lines[kNavigation].data(), lines[kNavigation].size() - 1, "{}/{}",
                             view->viewportUndo.size() + 1, steps);
        }
        const Viewport* viewport = &view->viewport;
        const char* flip = "";
        if (viewport->zoomX < 0.0f && viewport->zoomY < 0.0f) {
            flip = " flip XY";
        } else if (viewport->zoomX < 0.0f) {
            flip = " flip X";
        } else if (viewport->zoomY < 0.0f) {
            flip = " flip Y";
        }
        // The texel under the view center.
        std::format_to_n(lines[kView].data(), lines[kView].size() - 1, "{}, {} {:.1f}% {:.1f}\u00B0{}",
                         static_cast<std::int64_t>(std::floor(viewport->posX)),
                         static_cast<std::int64_t>(std::floor(viewport->posY)), std::abs(viewport->zoomX) * 100.0f,
                         viewport->rot * 180.0f / std::numbers::pi_v<float>, flip);
    }
    if (const Layer active = canvas ? canvas->activeLayer : kLayerInvalid; active != kLayerInvalid) {
        const LayerState& layer = canvas->layers[active];
        const std::size_t selected = LayersSelected(*canvas).size();
        const char* name = canvas->layerNames[active].data();
        const char* blendMode = TextGet(kBlendModeTexts[std::to_underlying(layer.blendMode)]);
        const float opacity = layer.opacity * 100.0f;
        if (selected > 1) {
            std::format_to_n(lines[kLayer].data(), lines[kLayer].size() - 1, "{} (+{}) {} {:.0f}%", name, selected - 1,
                             blendMode, opacity);
        } else {
            std::format_to_n(lines[kLayer].data(), lines[kLayer].size() - 1, "{} {} {:.0f}%", name, blendMode, opacity);
        }
    }
    const Color::Srgb color = tools.colors[tools.colorSlot];
    const auto channel = [](float value) {
        return std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f);
    };
    if (color.a < 1.0f) {
        std::format_to_n(lines[kColor].data(), lines[kColor].size() - 1, "#{:02X}{:02X}{:02X} {:.0f}%",
                         channel(color.r), channel(color.g), channel(color.b), color.a * 100.0f);
    } else {
        std::format_to_n(lines[kColor].data(), lines[kColor].size() - 1, "#{:02X}{:02X}{:02X}", channel(color.r),
                         channel(color.g), channel(color.b));
    }
    const ToolState& tool = ToolCurrent(tools);
    if (tool.target == ToolTarget::Color || tool.target == ToolTarget::ExportZone) {
        std::format_to_n(lines[kTool].data(), lines[kTool].size() - 1, "{}", tool.name.data());
    } else {
        const char* mode = tool.target == ToolTarget::Layer
                             ? TextGet(kBlendModeTexts[std::to_underlying(tool.blendMode)])
                             : TextGet(kSelectionOpTexts[std::to_underlying(tool.selectionOp)]);
        std::format_to_n(lines[kTool].data(), lines[kTool].size() - 1, "{} {}", tool.name.data(), mode);
    }

    ImFont* font = ImGui::GetFont();
    const float size = ImGui::GetFontSize() * 0.85f;
    const float margin = 10.0f * windowState.dpiScale;
    const float gap = size * 2.0f;
    const float shadow = std::max(1.0f, std::round(windowState.dpiScale));
    ImDrawList* drawList = ImGui::GetBackgroundDrawList();
    const float bottom = static_cast<float>(windowState.height) - margin;
    float right = static_cast<float>(windowState.width) - margin;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const char* line = lines[i].data();
        if (line[0] == '\0') {
            continue;
        }
        const ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, line);
        const ImVec2 pos(right - extent.x, bottom - extent.y);
        drawList->AddText(font, size, ImVec2(pos.x + shadow, pos.y + shadow), IM_COL32(0, 0, 0, 100), line);
        drawList->AddText(font, size, pos, IM_COL32(255, 255, 255, 170), line);
        right = pos.x;
        if (i == kColor) {
            const float side = std::round(extent.y * 0.75f);
            const float top = std::round(pos.y + ((extent.y - side) * 0.5f));
            const ImVec2 min(std::round(right - (size * 0.4f) - side), top);
            const ImVec2 max(min.x + side, top + side);
            drawList->AddRectFilled(ImVec2(min.x + shadow, min.y + shadow), ImVec2(max.x + shadow, max.y + shadow),
                                    IM_COL32(0, 0, 0, 100));
            drawList->AddRectFilled(min, max, ImGui::ColorConvertFloat4ToU32(ImVec4(color.r, color.g, color.b, 1.0f)));
            drawList->AddRect(min, max, IM_COL32(255, 255, 255, 170), 0.0f, 1.0f);
            right = min.x;
        }
        right -= gap;
    }
}

// The brush value being adjusted, around its center. Radius shows the brush outline. Opacity and
// hardness show the value's ring inside the faint ring of 1; hardness also draws the dab's falloff across it.
void BrushAdjustOverlay(Window window, const WindowState& windowState, const ToolsState& tools) noexcept {
    ZoneScopedN("BrushAdjustOverlay");
    const BrushAdjustState& adjust = gAppState.brushAdjust;
    if (adjust.mode == BrushAdjustMode::None || gAppState.canvasViews[adjust.view].window != window) {
        return;
    }
    const BrushState& brush = ToolCurrent(tools).brush;
    const float scale = windowState.dpiScale;
    const ImVec2 center(adjust.centerX, adjust.centerY);
    constexpr ImU32 kStrong = IM_COL32(40, 130, 230, 255);
    constexpr ImU32 kFaint = IM_COL32(40, 130, 230, 120);
    ImDrawList* drawList = ImGui::GetForegroundDrawList();

    const int param = BrushAdjustParam(ToolSource(tools, ToolCurrent(tools)).params, adjust.mode);
    float value = brush.params[static_cast<std::size_t>(std::max(param, 0))].value[0];
    if (adjust.mode == BrushAdjustMode::Radius) {
        const float radius = value * std::abs(gAppState.canvasViews[adjust.view].viewport.zoomX) * scale;
        drawList->AddCircle(center, radius, kStrong, 0, 2.0f * scale);
    } else {
        const float range = kBrushAdjustRangeDips * scale;
        if (adjust.mode == BrushAdjustMode::LayerOpacity) {
            value = gAppState.canvases[gAppState.canvasViews[adjust.view].canvas].layers[adjust.layer].opacity;
        }
        drawList->AddCircle(center, range, kFaint, 0, scale);
        drawList->AddCircle(center, value * range, kStrong, 0, 2.0f * scale);
    }

    // Shadowed so it reads over any paint, centered on x with its top at y.
    const auto label = [drawList](const char* text, float x, float y) {
        const ImVec2 pos(x - (ImGui::CalcTextSize(text).x * 0.5f), y);
        drawList->AddText(ImVec2(pos.x + 1.0f, pos.y + 1.0f), IM_COL32_BLACK, text);
        drawList->AddText(pos, IM_COL32_WHITE, text);
    };
    constexpr std::array kNames = {Text::AdjustRadius, Text::AdjustRadius, Text::AdjustOpacity, Text::AdjustHardness,
                                   Text::AdjustLayerOpacity};
    std::array<char, 16> text{};
    // A radius is whole from 1 up, see BrushAdjustApply.
    int decimals = 3;
    if (adjust.mode == BrushAdjustMode::Radius) {
        decimals = value >= 1.0f ? 0 : 1;
    }
    std::format_to_n(text.data(), text.size() - 1, "{:.{}f}", value, decimals);
    // The value at the center, the property it belongs to right above.
    const float lineHeight = ImGui::GetTextLineHeight();
    label(TextGet(kNames[std::to_underlying(adjust.mode)]), center.x, center.y - (lineHeight * 1.5f));
    label(text.data(), center.x, center.y - (lineHeight * 0.5f));
}

// What the user never sees: memory, jobs, transfers, the atlas, history and each canvas's tiles and queues. Plain
// English, as a tool for whoever works on the app.
void StatisticsWindow(Window window) noexcept {
    ZoneScopedN("StatisticsWindow");
    ImGui::SetNextWindowSize(ImVec2(420.0f, 560.0f), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(TextLabel(Text::Statistics), &gUiState.statisticsShown[window])) {
        ImGui::End();
        return;
    }
    const AppState& app = gAppState;
    constexpr double kMiB = 1024.0 * 1024.0;
    const auto mib = [](std::uint64_t bytes) {
        return static_cast<double>(bytes) / kMiB;
    };
    // A label and its value, in two columns.
    const auto row = [](const char* label, const char* format, auto... args) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(label);
        ImGui::TableNextColumn();
        if constexpr (sizeof...(args) == 0) {
            ImGui::TextUnformatted(format);
        } else {
            ImGui::Text(format, args...);
        }
    };
    const auto table = [](const char* id) {
        return ImGui::BeginTable(id, 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp);
    };

    if (ImGui::CollapsingHeader("Memory", ImGuiTreeNodeFlags_DefaultOpen) && table("memory")) {
        const PlatformMemory process = PlatformMemoryGet();
        const GraphicsMemory gpu = GraphicsMemoryGet();
        row("Process private", "%.1f MiB", mib(process.privateBytes));
        row("Working set", "%.1f MiB (peak %.1f)", mib(process.workingSet), mib(process.peakWorkingSet));
        row("GPU local", "%.1f of %.1f MiB", mib(gpu.localUsage), mib(gpu.localBudget));
        row("GPU non-local", "%.1f of %.1f MiB", mib(gpu.nonLocalUsage), mib(gpu.nonLocalBudget));
        ImGui::EndTable();
    }

    if (ImGui::CollapsingHeader("Frames", ImGuiTreeNodeFlags_DefaultOpen) && table("frames")) {
        const ImGuiIO& io = ImGui::GetIO();
        row("Frame", "%u", app.frame);
        row("This window", "%.1f ms, %.0f fps", io.DeltaTime * 1000.0f, io.Framerate);
        row("Busy", "%s", app.busy ? "yes: every window presents" : "no: presents after input");
        row("UI wants frames", "%s", UiWantsFrame(window) ? "yes" : "no");
        row("UI vertices", "%d in %d windows", io.MetricsRenderVertices, io.MetricsRenderWindows);
        ImGui::EndTable();
    }

    if (ImGui::CollapsingHeader("Jobs and transfers", ImGuiTreeNodeFlags_DefaultOpen) && table("jobs")) {
        const JobsCount jobs = JobsCountGet();
        row("Jobs pending", "%u on %u threads", jobs.pending, jobs.threads);
        row("Queued", "%u reads, %u writes, %u finished", jobs.reads, jobs.writes, jobs.finished);
        constexpr std::array kStates = {"free", "job", "ready", "record", "gpu"};
        for (const auto& [name, slots] : {std::pair{"Upload slots", &app.transfers.uploads},
                                          std::pair{"Download slots", &app.transfers.downloads}}) {
            std::array<int, kStates.size()> counts{};
            for (const TileSlot& slot : *slots) {
                ++counts[std::to_underlying(slot.state)];
            }
            row(name, "%d %s, %d %s, %d %s, %d %s, %d %s", counts[0], kStates[0], counts[1], kStates[1], counts[2],
                kStates[2], counts[3], kStates[3], counts[4], kStates[4]);
        }
        ImGui::EndTable();
    }

    if (ImGui::CollapsingHeader("Atlas and history", ImGuiTreeNodeFlags_DefaultOpen) && table("atlas")) {
        const TileAtlasState& atlas = app.atlas;
        std::array<int, kTileMipMax> cells{};
        int blocks = 0;
        for (std::size_t page = 0; page < std::size_t{atlas.count} * kTileAtlasPages; ++page) {
            blocks += std::popcount(atlas.used[page]);
            for (std::uint8_t b = 0; b < kTileAtlasBlocks;) {
                if (((atlas.used[page] >> b) & 1) == 0) {
                    ++b;
                    continue;
                }
                const TileAtlas a = TileAtlasPageAtlas(static_cast<TileAtlasPage>(page));
                const std::uint8_t level =
                    atlas.owners[a] ? atlas.owners[a]->pages[TileAtlasPageSlice(static_cast<TileAtlasPage>(page))][b].level : 0;
                ++cells[level];
                b = static_cast<std::uint8_t>(b + TileAtlasLevelBlocks(level));
            }
        }
        row("Atlases", "%d of %d (cap %d)", static_cast<int>(atlas.count), static_cast<int>(atlas.limit),
            static_cast<int>(kTileAtlasMax));
        row("Blocks used", "%d of %d", blocks, static_cast<int>(atlas.count) * kTileAtlasPages * kTileAtlasBlocks);
        row("Cells by level", "%d, %d, %d, %d", cells[0], cells[1], cells[2], cells[3]);
        const SelectionAtlasState& selAtlas = app.selectionAtlas;
        int selPages = 0;
        for (std::uint32_t c = 0; c < std::uint32_t{selAtlas.count} * kSelectionAtlasChunks; ++c) {
            selPages += std::popcount(selAtlas.used[c]);
        }
        row("Selection atlases", "%d of %d (%d / %d tiles)", static_cast<int>(selAtlas.count),
            static_cast<int>(selAtlas.limit), selPages, static_cast<int>(selAtlas.count) * kSelectionAtlasPages);
        const CanvasCacheStats cacheStats = CanvasCacheStatsGet();
        if (app.gpuVramMb > 0) {
            row("Tile cache budget", "VRAM %u / %u MiB, Disk (QOI) %u MiB", app.vramBudgetMb, app.gpuVramMb,
                app.diskCacheBudgetMb);
        } else {
            row("Tile cache budget", "VRAM %u MiB, Disk (QOI) %u MiB", app.vramBudgetMb, app.diskCacheBudgetMb);
        }
        row("Disk cache (QOI)", "%.1f / %u MiB (file %.1f MiB)", mib(cacheStats.qoiBytes), app.diskCacheBudgetMb,
            mib(cacheStats.diskBytes));
        const HistoryPoolState& pool = app.historyPool;
        const auto slotsUsed =
            pool.slotCapacity >= pool.freeSlots.size()
                ? pool.slotCapacity - static_cast<std::uint32_t>(pool.freeSlots.size())
                : 0u;
        row("History slots", "%u of %u (%.1f MiB VRAM, %.1f MiB Disk QOI)", slotsUsed, pool.slotCapacity,
            mib(std::uint64_t{slotsUsed} * kHistoryBlockBytes), mib(pool.diskQoiBytes));
        row("History ops", "%d waiting, %llu records pushed", static_cast<int>(pool.ops.size()),
            static_cast<unsigned long long>(pool.sequence));
        ImGui::EndTable();
    }

    for (const CanvasState& canvas : app.canvases) {
        if (canvas.id == kCanvasInvalid) {
            continue;
        }
        std::array<char, 64> title{};
        std::format_to_n(title.data(), title.size() - 1, "Canvas {}{}###canvas{}", canvas.id,
                         canvas.modified ? " (modified)" : "", canvas.id);
        if (!ImGui::CollapsingHeader(title.data()) || !table("canvas")) {
            continue;
        }
        std::array<int, kTileMipMax> levels{};
        int loaded = 0;
        int modified = 0;
        int cachedDisk = 0;
        int saved = 0;
        int composite = 0;
        int dirty = 0;
        int moving = 0;
        int evictable = 0;
        for (const TileState& tile : canvas.tiles) {
            ++levels[TileKeyMip(tile.key)];
            loaded += HasAnyFlag(tile.flags, TileFlags::Loaded) ? 1 : 0;
            modified += HasAnyFlag(tile.flags, TileFlags::Modified) ? 1 : 0;
            cachedDisk += HasAnyFlag(tile.flags, TileFlags::CachedDisk) ? 1 : 0;
            saved += HasAnyFlag(tile.flags, TileFlags::Saved) ? 1 : 0;
            composite += HasAnyFlag(tile.flags, TileFlags::Composite) ? 1 : 0;
            dirty += HasAnyFlag(tile.flags, TileFlags::Dirty) ? 1 : 0;
            moving += tile.transfer != TileTransfer::None ? 1 : 0;
            evictable += TileEvictable(canvas.id, tile) ? 1 : 0;
        }
        row("Tiles", "%d (by level %d, %d, %d, %d)", static_cast<int>(canvas.tiles.size()), levels[0], levels[1],
            levels[2], levels[3]);
        row("Loaded", "%d, %d in transfer, %d evictable", loaded, moving, evictable);
        row("Modified", "%d, %d in cache, %d saved", modified, cachedDisk, saved);
        row("Composites", "%d, %d dirty", composite, dirty);
        row("Queues", "%d creates, %d mip builds, %d composites", static_cast<int>(canvas.creates.size()),
            static_cast<int>(canvas.mipBuilds.size()), static_cast<int>(canvas.composites.size()));
        row("Wanted", "%d composites, %d deletes to save", static_cast<int>(canvas.compositeWants.size()),
            static_cast<int>(canvas.tileDeletes.size()));
        row("Layers", "%d in the order, %d ids free", static_cast<int>(canvas.layersOrder.size()),
            static_cast<int>(canvas.freeLayers.size()));
        const HistoryState& history = canvas.history;
        row("History", "%u of %d records, %d pending", history.current, static_cast<int>(history.records.size()),
            static_cast<int>(history.pending));
        row("History data", "%d blocks, %d tiles, %d layers", static_cast<int>(history.blocks.size()),
            static_cast<int>(history.tiles.size()), static_cast<int>(history.layers.size()));
        if (canvas.merge.result != kLayerInvalid) {
            row("Merge", "%d left, %d queued", static_cast<int>(canvas.merge.remaining.size()),
                static_cast<int>(canvas.merge.queued.size()));
        }
        for (const auto& [name, file] : {std::pair{"File", &canvas.file}, std::pair{"Disk cache", &canvas.cache}}) {
            if (file->env) {
                const CanvasFileSize size = CanvasFileSizeGet(*file);
                row(name, "%.1f MiB, %.1f used", mib(size.file), mib(size.used));
            } else {
                row(name, "none");
            }
        }
        ImGui::EndTable();
    }

    if (ImGui::CollapsingHeader("Stroke and input") && table("stroke")) {
        const StrokeState& stroke = app.stroke;
        if (stroke.canvas == kCanvasInvalid) {
            row("Stroke", "none");
        } else {
            constexpr std::array kShapes = {"brush",     "rect",       "lasso",      "transform",
                                            "fill rect", "fill lasso", "color adjust"};
            const auto pending = std::ranges::count_if(stroke.tiles, StrokeTilePending);
            row("Stroke", "%s on canvas %u%s", kShapes[std::to_underlying(stroke.shape)], stroke.canvas,
                stroke.ended ? ", ended" : "");
            row("Stroke tiles", "%d, %d pending", static_cast<int>(stroke.tiles.size()), static_cast<int>(pending));
            row("Stroke dabs", "%d", static_cast<int>(stroke.dabs.size()));
        }
        row("Transform", "%s", AppTransforming() ? (app.transform.held ? "held with Ctrl" : "open") : "none");
        const KeymapState& keymap = app.keymap;
        row("Keymap", "%d bindings, %d keys pending", static_cast<int>(keymap.bindings.size()),
            static_cast<int>(keymap.pendingLength));
        row("Held, repeating", "%d, %d", keymap.holding, keymap.repeating);
        row("Action requests", "%d", static_cast<int>(app.actionRequests.size()));
        ImGui::EndTable();
    }
    // The last debug.benchmark's timings, so far while it runs.
    const BenchmarkState& bench = app.benchmark;
    if ((bench.phase != BenchmarkPhase::None || !bench.results.empty())
        && ImGui::CollapsingHeader("Benchmark", ImGuiTreeNodeFlags_DefaultOpen) && table("benchmark")) {
        constexpr std::array kPhases = {
            "done", "painting", "navigating", "selecting", "layers", "history", "edit", "opening", "exporting",
        };
        row("Phase", "%s", kPhases[std::to_underlying(bench.phase)]);
        for (const BenchmarkResult& result : bench.results) {
            row(std::string(result.name).c_str(), "%.1f ms", result.milliseconds);
        }
        ImGui::EndTable();
    }
    ImGui::End();
}

// The chosen atlas's cells at mip 0, kTileAtlasDebugColumns per row, sized to the window width. Premultiplied cells are
// drawn as straight alpha, so translucent paint looks darker than on the canvas.
void BenchmarkWindow(Window window) noexcept {
    BenchmarkState& bench = gAppState.benchmark;
    const bool running = bench.phase != BenchmarkPhase::None;
    if (!running && !bench.finishedDialog) {
        return;
    }
    if (const auto state = WindowGetState(window); !state) {
        return;
    }

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const ImVec2 center = viewport->GetCenter();

    if (running) {
        ImGui::SetNextWindowPos(center, ImGuiCond_FirstUseEver, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(420.0f, 0.0f), ImGuiCond_Always);
        constexpr ImGuiWindowFlags kFlags =
            ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize;
        if (ImGui::Begin("Benchmark Running", nullptr, kFlags)) {
            constexpr std::array<const char*, 8> kLabels = {
                "Paint", "Navigate", "Selection", "Layers", "History", "Edit", "Open", "Export",
            };
            const int activeIndex = static_cast<int>(std::to_underlying(bench.phase)) - 1;
            for (int i = 0; i < static_cast<int>(kLabels.size()); ++i) {
                if (i > 0) {
                    ImGui::SameLine();
                    ImGui::TextDisabled(">");
                    ImGui::SameLine();
                }
                if (i < activeIndex) {
                    ImGui::TextColored(ImVec4(0.35f, 0.85f, 0.45f, 1.0f), "%s", kLabels[static_cast<std::size_t>(i)]);
                } else if (i == activeIndex) {
                    ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.25f, 1.0f), "%s", kLabels[static_cast<std::size_t>(i)]);
                } else {
                    ImGui::TextDisabled("%s", kLabels[static_cast<std::size_t>(i)]);
                }
            }
            ImGui::Spacing();
            ImGui::ProgressBar(bench.progress, ImVec2(-1.0f, 0.0f));
            ImGui::TextUnformatted(bench.status.c_str());

            const double elapsedSec =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - bench.totalStart).count();
            ImGui::TextDisabled("Elapsed: %.1f s", elapsedSec);

            if (!bench.results.empty() && ImGui::BeginTable("bench_live", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV)) {
                for (const BenchmarkResult& result : bench.results) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(result.name.data(), result.name.data() + result.name.size());
                    ImGui::TableNextColumn();
                    ImGui::Text("%.1f ms", result.milliseconds);
                }
                ImGui::EndTable();
            }
            ImGui::Spacing();
            if (ImGui::Button("Cancel", ImVec2(120.0f, 0.0f))) {
                bench.cancelRequested = true;
            }
        }
        ImGui::End();
        return;
    }

    // Finished dialog (modal).
    const char* title = bench.finishedOk ? "Benchmark Finished" : "Benchmark Stopped";
    ImGui::OpenPopup(title);
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(440.0f, 0.0f), ImGuiCond_Always);
    if (ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize)) {
        if (bench.finishedOk) {
            ImGui::Text("Benchmark finished in %.2f s.", bench.totalMs / 1000.0);
        } else {
            ImGui::TextWrapped("%s", bench.status.c_str());
        }
        ImGui::Spacing();
        if (!bench.results.empty()
            && ImGui::BeginTable("bench_done", 2,
                                 ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders | ImGuiTableFlags_ScrollY,
                                 ImVec2(0.0f, std::min(300.0f, 24.0f * static_cast<float>(bench.results.size() + 1))))) {
            ImGui::TableSetupColumn("Phase");
            ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthFixed, 100.0f);
            ImGui::TableHeadersRow();
            for (const BenchmarkResult& result : bench.results) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(result.name.data(), result.name.data() + result.name.size());
                ImGui::TableNextColumn();
                ImGui::Text("%.1f ms", result.milliseconds);
            }
            ImGui::EndTable();
        }
        ImGui::Spacing();
        if (ImGui::Button("OK", ImVec2(120.0f, 0.0f))) {
            bench.finishedDialog = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

void TileAtlasWindow(Window window) noexcept {
    ZoneScopedN("TileAtlasWindow");
    ImGui::SetNextWindowSize(ImVec2(400.0f, 450.0f), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(TextLabel(Text::TileAtlas), &gUiState.tileAtlasShown[window])) {
        ImGui::End();
        return;
    }
    int& mode = gUiState.tileAtlasMode[window];
    ImGui::RadioButton("Color (RGBA8)", &mode, 0);
    ImGui::SameLine();
    ImGui::RadioButton("Selection (R8)", &mode, 1);
    if (ImGui::Button("Clear Tile Pool")) {
        gAppState.debugClearTilePool = true;
        GraphicsWindowRequestFrame(window);
    }
    ImGui::SetItemTooltip("Evict all persisted and composite tiles from VRAM (including visible ones) to force a cold "
                          "reload.");
    ImGui::SameLine();
    if (ImGui::Button("Clear Disk Cache")) {
        gAppState.debugClearDiskCache = true;
        GraphicsWindowRequestFrame(window);
    }
    ImGui::SetItemTooltip("Reset the temporary on-disk tile cache while preserving any unsaved evicted tiles.");

    if (mode == 0) {
        const TileAtlasState& atlasState = gAppState.atlas;
        const int atlasCount = atlasState.count;
        int usedBlocks = 0;
        for (std::size_t page = 0; page < std::size_t{atlasState.count} * kTileAtlasPages; ++page) {
            usedBlocks += std::popcount(atlasState.used[page]);
        }
        ImGui::Text("%d of %d blocks used, %d atlases of %d", usedBlocks,
                    atlasCount * kTileAtlasPages * kTileAtlasBlocks, atlasCount, static_cast<int>(atlasState.limit));
        const auto busy = [](const auto& slots) {
            return static_cast<int>(
                std::ranges::count_if(slots, [](const TileSlot& slot) { return slot.state != TileSlotState::Free; }));
        };
        ImGui::Text("%d uploads, %d downloads in flight of %d", busy(gAppState.transfers.uploads),
                    busy(gAppState.transfers.downloads), static_cast<int>(gAppState.transfers.count));
        int& atlas = gUiState.tileAtlasIndex[window];
        ImGui::SliderInt("Atlas###atlas", &atlas, 0, atlasCount - 1, "%d", ImGuiSliderFlags_AlwaysClamp);
        atlas = std::clamp(atlas, 0, atlasCount - 1);

        const std::uint64_t texture = GraphicsTileAtlasDebugTexture(static_cast<TileAtlas>(atlas));
        if (texture == 0) {
            ImGui::TextUnformatted("The atlas texture could not be created.");
            ImGui::End();
            return;
        }
        constexpr float kColumns = kTileAtlasDebugColumns;
        constexpr float kRows = kTileAtlasDebugRows;
        const float cellSize = std::max(ImGui::GetContentRegionAvail().x / kColumns, 16.0f);
        ImDrawList* drawList = ImGui::GetWindowDrawList();
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        for (TileAtlasPage slice = 0; slice < kTileAtlasPages; ++slice) {
            const int cellRow = slice / kTileAtlasDebugColumns;
            const auto column = static_cast<float>(slice % kTileAtlasDebugColumns);
            const auto row = static_cast<float>(cellRow);
            const ImVec2 min(origin.x + (column * cellSize), origin.y + (row * cellSize));
            const ImVec2 max(min.x + cellSize, min.y + cellSize);
            drawList->AddImage(ImTextureRef(texture), min, max, ImVec2(column / kColumns, row / kRows),
                               ImVec2((column + 1.0f) / kColumns, (row + 1.0f) / kRows));
            drawList->AddRect(min, max, IM_COL32(128, 128, 128, 255));
        }
        ImGui::Dummy(ImVec2(cellSize * kColumns, cellSize * kRows));
    } else {
        const SelectionAtlasState& selState = gAppState.selectionAtlas;
        const int selCount = selState.count;
        int usedPages = 0;
        for (std::uint32_t c = 0; c < std::uint32_t{selState.count} * kSelectionAtlasChunks; ++c) {
            usedPages += std::popcount(selState.used[c]);
        }
        ImGui::Text("%d of %d tiles used, %d atlases of %d (16 MiB/atlas)", usedPages,
                    selCount * kSelectionAtlasPages, selCount, static_cast<int>(selState.limit));
        int& selAtlas = gUiState.selectionAtlasIndex[window];
        ImGui::SliderInt("Selection Atlas###selatlas", &selAtlas, 0, selCount - 1, "%d", ImGuiSliderFlags_AlwaysClamp);
        selAtlas = std::clamp(selAtlas, 0, selCount - 1);

        const std::uint64_t texture = GraphicsSelectionAtlasDebugTexture(static_cast<SelectionAtlas>(selAtlas));
        if (texture == 0) {
            ImGui::TextUnformatted("The selection atlas texture could not be created.");
            ImGui::End();
            return;
        }
        constexpr float kColumns = kSelectionAtlasDebugColumns;
        constexpr float kRows = kSelectionAtlasDebugRows;
        const float cellSize = std::max(ImGui::GetContentRegionAvail().x / kColumns, 12.0f);
        ImDrawList* drawList = ImGui::GetWindowDrawList();
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        for (SelectionPage slice = 0; slice < kSelectionAtlasPages; ++slice) {
            const int cellRow = slice / kSelectionAtlasDebugColumns;
            const auto column = static_cast<float>(slice % kSelectionAtlasDebugColumns);
            const auto row = static_cast<float>(cellRow);
            const ImVec2 min(origin.x + (column * cellSize), origin.y + (row * cellSize));
            const ImVec2 max(min.x + cellSize, min.y + cellSize);
            drawList->AddImage(ImTextureRef(texture), min, max, ImVec2(column / kColumns, row / kRows),
                               ImVec2((column + 1.0f) / kColumns, (row + 1.0f) / kRows));
            drawList->AddRect(min, max, IM_COL32(96, 96, 96, 255));
        }
        ImGui::Dummy(ImVec2(cellSize * kColumns, cellSize * kRows));
    }
    ImGui::End();
}

constexpr const char* kLayerDragPayload = "MIDORI_LAYER";

// Where `layer` lands when dropped on `target`, as a LayerMove height: right above a layer, inside a folder on top.
// kLayerInvalid when `target` is the layer or inside it.
[[nodiscard]] Layer LayerDropHeight(const CanvasState& canvas, Layer layer, Layer target) noexcept {
    const Layer top = canvas.layerHeights[layer];
    const auto count = static_cast<Layer>(canvas.layers[layer].descendants + 1);
    Layer height = canvas.layerHeights[target];
    if (height + count > top && height <= top) {
        return kLayerInvalid;
    }
    if (height > top) {
        height = static_cast<Layer>(height - count);
    }
    return HasAnyFlag(canvas.layers[target].flags, LayerFlags::Folder) ? height : static_cast<Layer>(height + 1);
}

void LayerPropertiesEdit(const CanvasState& canvas, Layer layer, const LayerProperties& before,
                         const LayerProperties& after) noexcept {
    if (LayerPropertiesSet(canvas.id, layer, after)) {
        LayerPropertiesCommit(canvas.id, std::span(&layer, 1), std::span(&before, 1));
    }
}

// The multi-select scope's requests on the rows shown, by index. Clearing clears the layers of closed folders too.
void LayerSelectionApply(CanvasState& canvas, std::span<const Layer> rows, const ImGuiMultiSelectIO& io) noexcept {
    std::vector<Layer>& selected = canvas.selectedLayers;
    for (const ImGuiSelectionRequest& request : io.Requests) {
        if (request.Type == ImGuiSelectionRequestType_SetAll) {
            selected.clear();
            if (request.Selected) {
                selected.assign(rows.begin(), rows.end());
            }
            continue;
        }
        if (request.Type != ImGuiSelectionRequestType_SetRange) {
            continue;
        }
        for (auto i = request.RangeFirstItem; i <= request.RangeLastItem; ++i) {
            const Layer layer = rows[static_cast<std::size_t>(i)];
            std::erase(selected, layer);
            if (request.Selected) {
                selected.push_back(layer);
            }
        }
    }
}

// The window's canvas layers, top first, one line each as in Photoshop, folders indented under theirs. Click picks the
// active layer, Ctrl+click and Shift+click select more, the blend mode and opacity then set all of them. Double click
// renames, drag moves one layer: onto a layer right above it, onto a folder inside it on top.
void LayersWindow(Window window) noexcept {
    ZoneScopedN("LayersWindow");
    ImGui::SetNextWindowSize(ImVec2(300.0f, 420.0f), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(TextLabel(Text::Layers), &gUiState.layersShown[window])) {
        ImGui::End();
        return;
    }
    const CanvasView view = AppWindowView(window);
    if (view == kCanvasViewInvalid) {
        ImGui::TextUnformatted(TextGet(Text::NoCanvas));
        ImGui::End();
        return;
    }
    CanvasState& canvas = gAppState.canvases[gAppState.canvasViews[view].canvas];

    // The blend mode and opacity over the list: the active layer's shown, every selected one's set.
    const Layer active = canvas.activeLayer;
    const std::vector<Layer> selected = LayersSelected(canvas);
    // As shown, so Ctrl+click adds to the active layer selected alone, and layers gone leave it.
    canvas.selectedLayers = selected;
    if (active != kLayerInvalid && !selected.empty()) {
        const LayerProperties shown = LayerPropertiesGet(canvas, active);
        int blendMode = std::to_underlying(shown.blendMode);
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.45f);
        const auto blendModeNames = TextsGet(kBlendModeTexts);
        if (ImGui::Combo("##blend", &blendMode, blendModeNames.data(), static_cast<int>(blendModeNames.size()))) {
            AppLayerBlendMode(window, static_cast<BlendMode>(blendMode));
        }
        ImGui::SameLine();
        float percent = shown.opacity * 100.0f;
        ImGui::SetNextItemWidth(-FLT_MIN);
        const bool changed =
            ImGui::SliderFloat("##opacity", &percent, 0.0f, 100.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp);
        // One undo step per drag, from where each layer started.
        std::vector<float>& before = gUiState.layerOpacitiesBefore[window];
        if (ImGui::IsItemActivated()) {
            before.clear();
            for (const Layer layer : selected) {
                before.push_back(canvas.layers[layer].opacity);
            }
        }
        if (changed) {
            for (const Layer layer : selected) {
                LayerProperties properties = LayerPropertiesGet(canvas, layer);
                properties.opacity = percent / 100.0f;
                if (!LayerPropertiesSet(canvas.id, layer, properties)) {
                    break;
                }
            }
        }
        if (ImGui::IsItemDeactivatedAfterEdit() && before.size() == selected.size()) {
            std::vector<LayerProperties> start;
            for (std::size_t i = 0; i < selected.size(); ++i) {
                start.push_back(LayerPropertiesGet(canvas, selected[i]));
                start.back().opacity = before[i];
            }
            LayerPropertiesCommit(canvas.id, selected, start);
        }
    }

    if (canvas.merge.result != kLayerInvalid) {
        ImGui::Text(TextGet(Text::Merging),
                    static_cast<int>(canvas.merge.remaining.size() + canvas.merge.queued.size()));
    }

    const float footer = ImGui::GetFrameHeightWithSpacing();
    struct Drop {
        Layer layer;
        Layer target;
    };
    Drop drop{.layer = kLayerInvalid, .target = kLayerInvalid};
    if (ImGui::BeginChild("rows", ImVec2(0.0f, -footer), ImGuiChildFlags_Borders)) {
        // The rows shown, top first: a closed folder's layers sit right below it.
        std::vector<std::uint16_t>& closed = gUiState.layerFoldersClosed[window];
        std::vector<Layer> rows;
        for (int h = static_cast<int>(canvas.layersOrder.size()) - 2; h >= 0; --h) {
            const Layer id = canvas.layersOrder[static_cast<std::size_t>(h)];
            rows.push_back(id);
            if (std::ranges::contains(closed, id)) {
                h -= canvas.layers[id].descendants;
            }
        }
        int selectedShown = 0;
        for (const Layer id : rows) {
            selectedShown += std::ranges::contains(selected, id) ? 1 : 0;
        }
        const ImGuiMultiSelectFlags flags =
            ImGuiMultiSelectFlags_ClearOnEscape | ImGuiMultiSelectFlags_ClearOnClickVoid;
        if (ImGuiMultiSelectIO* io = ImGui::BeginMultiSelect(flags, selectedShown, static_cast<int>(rows.size()))) {
            LayerSelectionApply(canvas, rows, *io);
        }
        const float indent = ImGui::GetStyle().IndentSpacing;
        for (std::size_t row = 0; row < rows.size(); ++row) {
            const Layer id = rows[row];
            const LayerState& layer = canvas.layers[id];
            const bool folder = HasAnyFlag(layer.flags, LayerFlags::Folder);
            int depth = 0;
            for (Layer p = canvas.layerParents[id]; canvas.layerParents[p] != kLayerInvalid;
                 p = canvas.layerParents[p]) {
                ++depth;
            }
            ImGui::PushID(id);

            bool visible = !HasAnyFlag(layer.flags, LayerFlags::Hidden);
            if (ImGui::Checkbox("##visible", &visible)) {
                const LayerProperties before = LayerPropertiesGet(canvas, id);
                LayerProperties after = before;
                after.hidden = !visible;
                LayerPropertiesEdit(canvas, id, before, after);
            }
            ImGui::SetItemTooltip("%s", TextGet(Text::LayerVisibleTip));
            ImGui::SameLine();
            bool locked = HasAnyFlag(layer.flags, LayerFlags::Locked);
            if (ImGui::Checkbox("##locked", &locked)) {
                const LayerProperties before = LayerPropertiesGet(canvas, id);
                LayerProperties after = before;
                after.locked = locked;
                LayerPropertiesEdit(canvas, id, before, after);
            }
            ImGui::SetItemTooltip("%s", TextGet(Text::LayerLockTip));
            ImGui::SameLine();
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (static_cast<float>(depth) * indent));
            if (folder) {
                const bool open = !std::ranges::contains(closed, id);
                if (ImGui::ArrowButton("##folder", open ? ImGuiDir_Down : ImGuiDir_Right)) {
                    if (open) {
                        closed.push_back(id);
                    } else {
                        std::erase(closed, id);
                    }
                }
                ImGui::SameLine();
            }

            if (gUiState.layerRenaming[window] == id) {
                std::array<char, 64>& text = gUiState.layerRename[window];
                ImGui::SetNextItemWidth(-FLT_MIN);
                if (ImGui::IsWindowAppearing() || !ImGui::IsAnyItemActive()) {
                    ImGui::SetKeyboardFocusHere();
                }
                const bool entered =
                    ImGui::InputText("##rename", text.data(), text.size(),
                                     ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
                if (entered) {
                    const LayerProperties before = LayerPropertiesGet(canvas, id);
                    LayerProperties after = before;
                    after.name = LayerName(text.data());
                    LayerPropertiesEdit(canvas, id, before, after);
                }
                if (entered || ImGui::IsItemDeactivated()) {
                    gUiState.layerRenaming[window] = -1;
                }
            } else {
                ImGui::SetNextItemSelectionUserData(static_cast<ImGuiSelectionUserData>(row));
                if (ImGui::Selectable(canvas.layerNames[id].data(), std::ranges::contains(selected, id),
                                      ImGuiSelectableFlags_AllowDoubleClick)) {
                    canvas.activeLayer = id;
                    if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                        gUiState.layerRenaming[window] = id;
                        gUiState.layerRename[window] = canvas.layerNames[id];
                    }
                }
                if (ImGui::BeginDragDropSource()) {
                    ImGui::SetDragDropPayload(kLayerDragPayload, &id, sizeof(id));
                    ImGui::TextUnformatted(canvas.layerNames[id].data());
                    ImGui::EndDragDropSource();
                }
                // Moved once the list is drawn, not while it is walked.
                if (ImGui::BeginDragDropTarget()) {
                    if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(kLayerDragPayload)) {
                        std::memcpy(&drop.layer, payload->Data, sizeof(drop.layer));
                        drop.target = id;
                    }
                    ImGui::EndDragDropTarget();
                }
            }
            ImGui::PopID();
        }
        if (ImGuiMultiSelectIO* io = ImGui::EndMultiSelect()) {
            LayerSelectionApply(canvas, rows, *io);
        }
    }
    ImGui::EndChild();
    if (drop.layer != kLayerInvalid) {
        if (const Layer height = LayerDropHeight(canvas, drop.layer, drop.target); height != kLayerInvalid) {
            if (const auto res = LayerMove(canvas.id, drop.layer, height); !res) {
                MIDORI_LOG_TRACE("layers window: move: {}", ErrorMessage(res.error()));
            }
        }
    }

    if (ImGui::Button(TextLabel(Text::LayerNew))) {
        AppLayerNew(window, false);
    }
    ImGui::SameLine();
    if (ImGui::Button(TextLabel(Text::FolderNew))) {
        AppLayerNew(window, true);
    }
    ImGui::SameLine();
    if (ImGui::Button(TextLabel(Text::LayerDelete))) {
        AppLayerDelete(window);
    }
    ImGui::SameLine();
    if (ImGui::Button(TextLabel(Text::LayerUp))) {
        AppLayerMove(window, true);
    }
    ImGui::SameLine();
    if (ImGui::Button(TextLabel(Text::LayerDown))) {
        AppLayerMove(window, false);
    }
    ImGui::SameLine();
    if (ImGui::Button(TextLabel(Text::LayerMerge))) {
        AppLayerMerge(window);
    }
    ImGui::End();
}

// What applies to the whole app and is kept between runs, one section per topic.
struct MemoryTier {
    const char* name;
    std::uint32_t* valueMb;
    std::uint32_t minMb;
    std::uint32_t maxMb;
    std::uint32_t stepMb;
    float usedMb;
    ImU32 color;
};

void FormatMemoryMb(std::span<char> buf, float mb) noexcept {
    if (mb <= 0.5f) {
        std::format_to_n(buf.data(), buf.size() - 1, "Off");
    } else if (mb >= 1024.0f) {
        std::format_to_n(buf.data(), buf.size() - 1, "{:.1f} GB", mb / 1024.0f);
    } else {
        std::format_to_n(buf.data(), buf.size() - 1, "{:.0f} MB", mb);
    }
}

// Unity LOD-Group-style horizontal multi-tier memory bar with draggable dividers and a live usage marker.
// Returns true if any tier's budget changed.
bool MemoryTierBar(const char* id, std::span<MemoryTier> tiers, const char* overflowLabel, const char* tooltip) noexcept {
    if (tiers.empty()) {
        return false;
    }
    ImGui::PushID(id);
    const float availW = std::max(ImGui::GetContentRegionAvail().x, 180.0f);
    constexpr float kBarH = 42.0f;
    constexpr float kEvictW = 46.0f;
    constexpr float kMinSegW = 38.0f;
    constexpr float kDividerHitW = 10.0f;

    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const ImVec2 barMin = origin;
    const ImVec2 barMax(origin.x + availW, barMin.y + kBarH);
    const float tiersW = std::max(availW - kEvictW, kMinSegW * static_cast<float>(tiers.size()));

    // Compute sqrt-weighted visual widths so small VRAM tiers stay readable and easy to grab alongside multi-GB Disk.
    std::array<float, 8> weights{};
    float weightSum = 0.0f;
    const std::size_t n = std::min(tiers.size(), weights.size());
    for (std::size_t i = 0; i < n; ++i) {
        const float w = std::sqrt(static_cast<float>(*tiers[i].valueMb) + 64.0f);
        weights[i] = w;
        weightSum += w;
    }
    std::array<float, 8> segW{};
    const float flexW = std::max(0.0f, tiersW - (kMinSegW * static_cast<float>(n)));
    for (std::size_t i = 0; i < n; ++i) {
        segW[i] = kMinSegW + (weightSum > 0.0f ? flexW * (weights[i] / weightSum) : 0.0f);
    }

    // Segment x boundaries: xEdge[0] .. xEdge[n] for tiers, xEdge[n+1] = barMax.x for overflow.
    std::array<float, 10> xEdge{};
    xEdge[0] = barMin.x;
    for (std::size_t i = 0; i < n; ++i) {
        xEdge[i + 1] = xEdge[i] + segW[i];
    }
    xEdge[n + 1] = barMax.x;

    ImDrawList* draw = ImGui::GetWindowDrawList();
    bool changed = false;
    int activeDivider = -1;
    int hoveredTier = -1;

    // Interactive draggable dividers on the right edge of each tier.
    static std::array<float, 8> dragAccum{};
    for (std::size_t i = 0; i < n; ++i) {
        ImGui::PushID(static_cast<int>(i));
        const float divX = xEdge[i + 1];
        ImGui::SetCursorScreenPos(ImVec2(divX - (kDividerHitW * 0.5f), barMin.y));
        ImGui::InvisibleButton("##div", ImVec2(kDividerHitW, kBarH));
        const bool hovered = ImGui::IsItemHovered();
        const bool active = ImGui::IsItemActive();
        if (hovered || active) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
            activeDivider = static_cast<int>(i);
        }
        if (ImGui::IsItemActivated()) {
            dragAccum[i] = static_cast<float>(*tiers[i].valueMb);
        }
        if (active && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.0f)) {
            const float dx = ImGui::GetIO().MouseDelta.x;
            if (dx != 0.0f) {
                const float range = static_cast<float>(tiers[i].maxMb - tiers[i].minMb);
                const float mbPerPx = std::max(range / std::max(tiersW * 0.65f, 120.0f), 1.0f);
                dragAccum[i] = std::clamp(dragAccum[i] + (dx * mbPerPx), static_cast<float>(tiers[i].minMb),
                                          static_cast<float>(tiers[i].maxMb));
                const std::uint32_t step = std::max<std::uint32_t>(tiers[i].stepMb, 1u);
                const auto snapped = static_cast<std::uint32_t>(std::lround(dragAccum[i] / static_cast<float>(step)))
                                   * step;
                const std::uint32_t clamped = std::clamp(snapped, tiers[i].minMb, tiers[i].maxMb);
                if (clamped != *tiers[i].valueMb) {
                    *tiers[i].valueMb = clamped;
                    changed = true;
                }
            }
        }
        ImGui::PopID();
    }

    // Hover detection on segments for tooltip & highlight.
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    if (ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) && mouse.x >= barMin.x
        && mouse.x <= barMax.x && mouse.y >= barMin.y && mouse.y <= barMax.y) {
        for (std::size_t i = 0; i <= n; ++i) {
            if (mouse.x >= xEdge[i] && mouse.x <= xEdge[i + 1]) {
                hoveredTier = static_cast<int>(i);
                break;
            }
        }
    }

    // Draw tier segments.
    for (std::size_t i = 0; i < n; ++i) {
        const ImVec2 p0(xEdge[i], barMin.y);
        const ImVec2 p1(xEdge[i + 1], barMax.y);
        const bool disabled = *tiers[i].valueMb == 0;
        const ImU32 fill = disabled ? IM_COL32(42, 42, 46, 255) : tiers[i].color;
        draw->AddRectFilled(p0, p1, fill);

        // Per-tier usage progress bar pinned along the bottom of the segment.
        if (!disabled) {
            constexpr float kProgH = 4.0f;
            const float padX = 2.0f;
            const float trackX0 = p0.x + padX;
            const float trackX1 = std::max(trackX0, p1.x - padX);
            const float trackY1 = p1.y - 2.0f;
            const float trackY0 = trackY1 - kProgH;
            draw->AddRectFilled(ImVec2(trackX0, trackY0), ImVec2(trackX1, trackY1), IM_COL32(0, 0, 0, 90));
            if (tiers[i].usedMb > 0.0f) {
                const float frac = std::clamp(tiers[i].usedMb / static_cast<float>(*tiers[i].valueMb), 0.0f, 1.0f);
                const float fillW = std::max((trackX1 - trackX0) * frac, 2.0f);
                draw->AddRectFilled(ImVec2(trackX0, trackY0), ImVec2(std::min(trackX0 + fillW, trackX1), trackY1),
                                    IM_COL32(58, 178, 232, 255));
            }
        }

        draw->PushClipRect(ImVec2(p0.x + 3.0f, p0.y + 2.0f), ImVec2(p1.x - 3.0f, p1.y - 2.0f), true);
        draw->AddText(ImVec2(p0.x + 5.0f, p0.y + 4.0f),
                      disabled ? IM_COL32(150, 150, 155, 255) : IM_COL32(235, 238, 242, 255), tiers[i].name);
        std::array<char, 32> valBuf{};
        FormatMemoryMb(valBuf, static_cast<float>(*tiers[i].valueMb));
        draw->AddText(ImVec2(p0.x + 5.0f, p0.y + 19.0f),
                      disabled ? IM_COL32(130, 130, 135, 255) : IM_COL32(205, 212, 220, 255), valBuf.data());
        draw->PopClipRect();

        if (hoveredTier == static_cast<int>(i) && activeDivider < 0) {
            draw->AddRect(ImVec2(p0.x + 0.5f, p0.y + 0.5f), ImVec2(p1.x - 0.5f, p1.y - 0.5f),
                          IM_COL32(82, 158, 235, 255), 0.0f, 1.5f);
        }
    }

    // Draw overflow ("Evict") segment on the right.
    {
        const ImVec2 p0(xEdge[n], barMin.y);
        const ImVec2 p1(xEdge[n + 1], barMax.y);
        draw->AddRectFilled(p0, p1, IM_COL32(96, 26, 26, 255));
        draw->PushClipRect(ImVec2(p0.x + 3.0f, p0.y + 2.0f), ImVec2(p1.x - 3.0f, p1.y - 2.0f), true);
        draw->AddText(ImVec2(p0.x + 5.0f, p0.y + 4.0f), IM_COL32(235, 210, 210, 255), overflowLabel);
        draw->AddText(ImVec2(p0.x + 5.0f, p0.y + 19.0f), IM_COL32(200, 165, 165, 255), "0%");
        draw->PopClipRect();
    }

    // Outer border & vertical divider lines.
    draw->AddRect(barMin, barMax, IM_COL32(22, 22, 26, 255));
    for (std::size_t i = 0; i < n; ++i) {
        const float divX = xEdge[i + 1];
        const bool hot = activeDivider == static_cast<int>(i);
        draw->AddLine(ImVec2(divX, barMin.y), ImVec2(divX, barMax.y),
                      hot ? IM_COL32(120, 200, 255, 255) : IM_COL32(20, 20, 24, 255), hot ? 2.0f : 1.0f);
    }

    // Reserve full widget bounds so ImGui layout advances cleanly.
    ImGui::SetCursorScreenPos(origin);
    ImGui::Dummy(ImVec2(availW, kBarH));

    // Detailed tooltip when hovering the bar or dragging a divider.
    if (hoveredTier >= 0 || activeDivider >= 0) {
        ImGui::BeginTooltip();
        if (tooltip && tooltip[0] != '\0') {
            ImGui::PushTextWrapPos(320.0f);
            ImGui::TextUnformatted(tooltip);
            ImGui::PopTextWrapPos();
            ImGui::Separator();
        }
        for (std::size_t i = 0; i < n; ++i) {
            std::array<char, 32> uBuf{};
            std::array<char, 32> cBuf{};
            std::array<char, 32> mBuf{};
            FormatMemoryMb(uBuf, tiers[i].usedMb);
            FormatMemoryMb(cBuf, static_cast<float>(*tiers[i].valueMb));
            FormatMemoryMb(mBuf, static_cast<float>(tiers[i].maxMb));
            ImGui::Text("%s: %s / %s (max %s)", tiers[i].name, tiers[i].usedMb > 0.5f ? uBuf.data() : "0 MB",
                        cBuf.data(), mBuf.data());
        }
        ImGui::EndTooltip();
    }

    ImGui::PopID();
    return changed;
}

void SettingsWindow(Window window) noexcept {
    ZoneScopedN("SettingsWindow");
    ImGui::SetNextWindowSize(ImVec2(360.0f, 200.0f), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(TextLabel(Text::Settings), &gUiState.settingsShown[window])) {
        ImGui::End();
        return;
    }
    ImGui::SeparatorText(TextGet(Text::SettingsDisplay));
    const char* shown = TextGet(Text::LanguageSystem);
    for (const LanguageInfo& language : kLanguages) {
        if (gAppState.language == language.code) {
            shown = language.name;
        }
    }
    if (ImGui::BeginCombo(TextLabel(Text::Language), shown)) {
        if (ImGui::Selectable(TextGet(Text::LanguageSystem), gAppState.language.empty())) {
            ActionRequestPush(window, ActionId::SettingsLanguage, 0);
        }
        for (const LanguageInfo& language : kLanguages) {
            if (ImGui::Selectable(language.name, gAppState.language == language.code)) {
                ActionRequestPush(window, ActionId::SettingsLanguage, language.id);
            }
        }
        ImGui::EndCombo();
    }
    const auto filterNames = TextsGet(kFilterTexts);
    int filter = std::to_underlying(gAppState.canvasFilter);
    if (ImGui::Combo(TextLabel(Text::CanvasFilter), &filter, filterNames.data(),
                     static_cast<int>(filterNames.size()))) {
        ActionRequestPush(window, ActionId::SettingsCanvasFilter, static_cast<std::uint32_t>(filter));
    }
    ImGui::SetItemTooltip("%s", TextGet(Text::CanvasFilterTip));
    ImGui::SliderFloat(TextLabel(Text::TileLodBias), &gAppState.tileLodBias, kTileLodBiasMin, kTileLodBiasMax, "%+.2f",
                       ImGuiSliderFlags_AlwaysClamp);
    ImGui::SetItemTooltip("%s", TextGet(Text::TileLodBiasTip));
    ImGui::TextUnformatted(TextGet(Text::VramBudget));
    const std::uint32_t vramMaxMb = gAppState.gpuVramMb >= kVramBudgetMinMb
                                      ? std::min<std::uint32_t>(kVramBudgetMaxMb, gAppState.gpuVramMb)
                                      : kVramBudgetMaxMb;
    const float vramUsedMb = (static_cast<float>(gAppState.atlas.count) * (64.0f / 3.0f))
                           + (static_cast<float>(gAppState.selectionAtlas.count) * 16.0f);
    const CanvasCacheStats cacheStats = CanvasCacheStatsGet();
    const float qoiUsedMb = static_cast<float>(cacheStats.qoiBytes) / (1024.0f * 1024.0f);
    std::array<MemoryTier, 2> tileTiers = {
        MemoryTier{
            .name = "VRAM",
            .valueMb = &gAppState.vramBudgetMb,
            .minMb = kVramBudgetMinMb,
            .maxMb = vramMaxMb,
            .stepMb = 64u,
            .usedMb = vramUsedMb,
            .color = IM_COL32(95, 128, 28, 255),
        },
        MemoryTier{
            .name = "Disk (QOI)",
            .valueMb = &gAppState.diskCacheBudgetMb,
            .minMb = kDiskCacheBudgetMinMb,
            .maxMb = kDiskCacheBudgetMaxMb,
            .stepMb = 128u,
            .usedMb = qoiUsedMb,
            .color = IM_COL32(36, 78, 92, 255),
        },
    };
    if (MemoryTierBar("TileCacheBudget", tileTiers, "Evict", TextGet(Text::VramBudgetTip))) {
        AppVramBudgetApply();
    }
    ImGui::TextUnformatted(TextGet(Text::HistoryBudget));
    const std::uint32_t histVramMaxMb = gAppState.gpuVramMb >= kHistoryVramBudgetMinMb
                                          ? std::min<std::uint32_t>(kHistoryVramBudgetMaxMb, gAppState.gpuVramMb / 2u)
                                          : kHistoryVramBudgetMaxMb;
    const std::uint32_t histSlotsUsed =
        gAppState.historyPool.slotCapacity >= gAppState.historyPool.freeSlots.size()
            ? gAppState.historyPool.slotCapacity - static_cast<std::uint32_t>(gAppState.historyPool.freeSlots.size())
            : 0u;
    const float histVramUsedMb =
        static_cast<float>(static_cast<double>(histSlotsUsed) * kHistoryBlockBytes / (1024.0 * 1024.0));
    const float histDiskUsedMb =
        static_cast<float>(static_cast<double>(gAppState.historyPool.diskQoiBytes) / (1024.0 * 1024.0));
    std::array<MemoryTier, 2> historyTiers = {
        MemoryTier{
            .name = "VRAM",
            .valueMb = &gAppState.historyVramBudgetMb,
            .minMb = kHistoryVramBudgetMinMb,
            .maxMb = std::max(kHistoryVramBudgetMinMb, histVramMaxMb),
            .stepMb = 32u,
            .usedMb = histVramUsedMb,
            .color = IM_COL32(95, 128, 28, 255),
        },
        MemoryTier{
            .name = "Disk (QOI)",
            .valueMb = &gAppState.historyDiskBudgetMb,
            .minMb = kHistoryDiskBudgetMinMb,
            .maxMb = kHistoryDiskBudgetMaxMb,
            .stepMb = 128u,
            .usedMb = histDiskUsedMb,
            .color = IM_COL32(36, 78, 92, 255),
        },
    };
    if (MemoryTierBar("HistoryBudget", historyTiers, "Drop", TextGet(Text::HistoryBudgetTip))) {
        HistoryBudgetApply();
    }
    int transferSlots = static_cast<int>(gAppState.tileTransferSlots);
    if (ImGui::SliderInt(TextLabel(Text::TileTransferSlots), &transferSlots,
                         static_cast<int>(kTileTransferSlotsMin), static_cast<int>(kTileTransferSlotsMax), "%d",
                         ImGuiSliderFlags_AlwaysClamp)) {
        gAppState.tileTransferSlots = static_cast<TileTransferSlot>(transferSlots);
    }
    ImGui::SetItemTooltip("%s", TextGet(Text::TileTransferSlotsTip));
    int uploadsPerFrame = static_cast<int>(gAppState.tileUploadsPerFrame);
    if (ImGui::SliderInt(TextLabel(Text::TileUploadsPerFrame), &uploadsPerFrame, 1,
                         static_cast<int>(kTileTransferSlotsMax), "%d", ImGuiSliderFlags_AlwaysClamp)) {
        gAppState.tileUploadsPerFrame = static_cast<TileTransferSlot>(uploadsPerFrame);
    }
    ImGui::SetItemTooltip("%s", TextGet(Text::TileUploadsPerFrameTip));
    // In percent, as the view panel shows the zoom.
    constexpr ImGuiSliderFlags kZoomFlags = ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp;
    ImGui::Checkbox(TextLabel(Text::ZoomDefaultTargetDpi), &gAppState.zoomDefaultTargetDpi);
    ImGui::SetItemTooltip("%s", TextGet(Text::ZoomDefaultTargetDpiTip));
    ImGui::BeginDisabled(gAppState.zoomDefaultTargetDpi);
    float zoomDefault = gAppState.zoomDefault * 100.0f;
    if (ImGui::SliderFloat(TextLabel(Text::ZoomDefault), &zoomDefault, kViewportZoomMin * 100.0f,
                           kViewportZoomMax * 100.0f, "%.1f%%", kZoomFlags)) {
        gAppState.zoomDefault = std::clamp(zoomDefault / 100.0f, gAppState.zoomMin, gAppState.zoomMax);
    }
    ImGui::EndDisabled();
    float zoomMin = gAppState.zoomMin * 100.0f;
    if (ImGui::SliderFloat(TextLabel(Text::ZoomMin), &zoomMin, kViewportZoomMin * 100.0f, kViewportZoomMax * 100.0f,
                           "%.1f%%", kZoomFlags)) {
        gAppState.zoomMin = std::min(zoomMin / 100.0f, gAppState.zoomMax);
        gAppState.zoomDefault = std::max(gAppState.zoomDefault, gAppState.zoomMin);
    }
    ImGui::SetItemTooltip(TextGet(Text::ZoomMinTip), AppZoomSupported(window) * 100.0f);
    float zoomMax = gAppState.zoomMax * 100.0f;
    if (ImGui::SliderFloat(TextLabel(Text::ZoomMax), &zoomMax, kViewportZoomMin * 100.0f, kViewportZoomMax * 100.0f,
                           "%.1f%%", kZoomFlags)) {
        gAppState.zoomMax = std::max(zoomMax / 100.0f, gAppState.zoomMin);
        gAppState.zoomDefault = std::min(gAppState.zoomDefault, gAppState.zoomMax);
    }
    ImGui::Checkbox(TextLabel(Text::TagZoneShown), &gUiState.preferences.tagZoneShown);
    ImGui::SetItemTooltip("%s", TextGet(Text::TagZoneShownTip));
    ImGui::Checkbox(TextLabel(Text::ExportZoneFramesShown), &gUiState.preferences.exportZoneFramesShown);
    ImGui::SetItemTooltip("%s", TextGet(Text::ExportZoneFramesShownTip));
    ImGui::Checkbox(TextLabel(Text::ExportZoneGuidesShown), &gUiState.preferences.exportZoneGuidesShown);
    ImGui::SliderFloat(TextLabel(Text::CanvasDpi), &gAppState.canvasDpi, kCanvasDpiMin, kCanvasDpiMax, "%.0f DPI",
                       ImGuiSliderFlags_AlwaysClamp);
    ImGui::SetItemTooltip("%s", TextGet(Text::CanvasDpiTip));
    {
        const auto ws = WindowGetState(window);
        const float dpi = ws ? ws->dpiScale : 1.0f;
        float displayPpi = EffectiveDisplayPpi(dpi);
        const bool calibrated = gAppState.displayPpi > 0.0f;
        const float resetW = calibrated
                                 ? (ImGui::CalcTextSize(TextGet(Text::DisplayPpiReset)).x
                                    + (ImGui::GetStyle().FramePadding.x * 2.0f) + ImGui::GetStyle().ItemInnerSpacing.x)
                                 : 0.0f;
        ImGui::SetNextItemWidth(std::max(60.0f, ImGui::CalcItemWidth() - resetW));
        if (ImGui::SliderFloat(TextLabel(Text::DisplayPpi), &displayPpi, kDisplayPpiMin, kDisplayPpiMax,
                               calibrated ? "%.1f PPI" : "%.1f PPI (Auto)", ImGuiSliderFlags_AlwaysClamp)) {
            gAppState.displayPpi = displayPpi;
        }
        ImGui::SetItemTooltip("%s", TextGet(Text::DisplayPpiTip));
        if (calibrated) {
            ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
            if (ImGui::Button(TextLabel(Text::DisplayPpiReset))) {
                gAppState.displayPpi = 0.0f;
            }
        }

        // Physical calibration ruler: metric (cm/mm) along the top edge, imperial (inches) along the bottom edge.
        // Dragging horizontally stretches or shrinks the ruler to match a physical ruler held against the screen.
        const float availW = std::max(120.0f, ImGui::GetContentRegionAvail().x);
        const float rulerH = std::round(56.0f * dpi);
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        ImGui::InvisibleButton("##DisplayPpiRuler", ImVec2(availW, rulerH));
        if (ImGui::IsItemHovered() || ImGui::IsItemActive()) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        }
        if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.0f)) {
            const float dx = ImGui::GetIO().MouseDelta.x;
            if (dx != 0.0f) {
                const float factor = std::max(0.5f, 1.0f + (dx / std::max(120.0f, availW)));
                gAppState.displayPpi = std::clamp(EffectiveDisplayPpi(dpi) * factor, kDisplayPpiMin, kDisplayPpiMax);
            }
        }
        const float rulerPpi = EffectiveDisplayPpi(dpi);
        const float pxPerInch = rulerPpi;
        const float pxPerCm = rulerPpi / 2.54f;
        const float pxPerMm = rulerPpi / 25.4f;
        const float padL = std::round(8.0f * dpi);
        const float startX = origin.x + padL;
        const float endX = origin.x + availW - padL;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImFont* font = ImGui::GetFont();
        const float fontSize = ImGui::GetFontSize() * 0.78f;

        dl->AddRectFilled(origin, ImVec2(origin.x + availW, origin.y + rulerH), IM_COL32(24, 26, 30, 255),
                          std::round(3.0f * dpi));
        dl->AddRect(origin, ImVec2(origin.x + availW, origin.y + rulerH), IM_COL32(72, 78, 88, 255),
                    std::round(3.0f * dpi));

        const ImU32 tickMajor = IM_COL32(225, 232, 240, 235);
        const ImU32 tickHalf = IM_COL32(175, 185, 198, 200);
        const ImU32 tickMinor = IM_COL32(125, 135, 148, 150);
        const ImU32 labelCol = IM_COL32(205, 214, 224, 230);

        // Top edge: metric (cm / mm).
        const int maxMm = static_cast<int>(std::floor((endX - startX) / std::max(1.0f, pxPerMm)));
        for (int mm = 0; mm <= maxMm; ++mm) {
            const float x = std::round(startX + (static_cast<float>(mm) * pxPerMm));
            if (x > endX) {
                break;
            }
            const bool isCm = (mm % 10) == 0;
            const bool isHalfCm = (mm % 5) == 0;
            const float len = std::round((isCm ? 13.0f : (isHalfCm ? 9.0f : 5.0f)) * dpi);
            dl->AddLine(ImVec2(x, origin.y), ImVec2(x, origin.y + len),
                        isCm ? tickMajor : (isHalfCm ? tickHalf : tickMinor), 1.0f);
            if (isCm) {
                const int cm = mm / 10;
                const std::string lbl = cm == 0 ? "0 cm" : std::format("{}", cm);
                dl->AddText(font, fontSize, ImVec2(x + std::round(2.0f * dpi), origin.y + std::round(13.0f * dpi)),
                            labelCol, lbl.c_str());
            }
        }

        // Bottom edge: imperial (inches, 1/8" subdivisions).
        const float pxPerEighth = pxPerInch / 8.0f;
        const int maxEighths = static_cast<int>(std::floor((endX - startX) / std::max(1.0f, pxPerEighth)));
        const float bottomY = origin.y + rulerH;
        for (int e = 0; e <= maxEighths; ++e) {
            const float x = std::round(startX + (static_cast<float>(e) * pxPerEighth));
            if (x > endX) {
                break;
            }
            const bool isInch = (e % 8) == 0;
            const bool isHalf = (e % 4) == 0;
            const bool isQuarter = (e % 2) == 0;
            const float len = std::round((isInch ? 13.0f : (isHalf ? 10.0f : (isQuarter ? 7.0f : 4.0f))) * dpi);
            dl->AddLine(ImVec2(x, bottomY), ImVec2(x, bottomY - len),
                        isInch ? tickMajor : (isHalf ? tickHalf : tickMinor), 1.0f);
            if (isInch) {
                const int in = e / 8;
                const std::string lbl = in == 0 ? "0 in" : std::format("{}\"", in);
                const ImVec2 sz = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, lbl.c_str());
                dl->AddText(font, fontSize,
                            ImVec2(x + std::round(2.0f * dpi), bottomY - std::round(13.0f * dpi) - sz.y), labelCol,
                            lbl.c_str());
            }
        }
        (void)pxPerCm;
        ImGui::TextDisabled("%s", TextGet(Text::DisplayPpiRulerHint));
    }
    ImGui::Checkbox(TextLabel(Text::MoveGridEnabled), &gUiState.preferences.moveGridEnabled);
    if (gUiState.preferences.moveGridEnabled) {
        ImGui::SliderFloat(TextLabel(Text::MoveGridDensity), &gUiState.preferences.moveGridDensity, 0.25f, 4.0f,
                           "%.2fx");
        ImGui::SliderFloat(TextLabel(Text::MoveGridOpacity), &gUiState.preferences.moveGridOpacity, 0.05f, 0.8f,
                           "%.2f");
        ImGui::Checkbox(TextLabel(Text::MoveGridShowScale), &gUiState.preferences.moveGridShowScale);
    }
    ImGui::Checkbox(TextLabel(Text::TransparentWindow), &gAppState.transparentWindow);
    ImGui::SetItemTooltip("%s", TextGet(Text::TransparentWindowTip));
    ImGui::Checkbox(TextLabel(Text::Vsync), &gAppState.vsync);
    ImGui::SetItemTooltip("%s", TextGet(Text::VsyncTip));
    int maxFps = static_cast<int>(gAppState.maxFps);
    if (ImGui::SliderInt(TextLabel(Text::MaxFps), &maxFps, 0, 360, maxFps == 0 ? "Unlimited" : "%d FPS",
                         ImGuiSliderFlags_AlwaysClamp)) {
        gAppState.maxFps = static_cast<std::uint32_t>(maxFps);
    }
    ImGui::SetItemTooltip("%s", TextGet(Text::MaxFpsTip));
    ImGui::SeparatorText(TextGet(Text::SettingsFiles));
    ImGui::Checkbox(TextLabel(Text::ReopenFiles), &gAppState.reopenFiles);
    ImGui::End();
}

struct HelpEntry {
    Text keys;
    Text action;
};

constexpr std::array kHelpPaint = {
    HelpEntry{.keys = Text::GestureLeftDrag, .action = Text::GesturePaint},
    HelpEntry{.keys = Text::GestureCtrlHold, .action = Text::GestureCtrlTransform},
    HelpEntry{.keys = Text::GestureRightDrag, .action = Text::GesturePan},
    HelpEntry{.keys = Text::GestureWheel, .action = Text::GestureZoomPointer},
    HelpEntry{.keys = Text::GestureRightDragWheel, .action = Text::GestureRotatePointer},
};
constexpr std::array kHelpErase = {
    HelpEntry{.keys = Text::GestureLeftDrag, .action = Text::GestureErase},
    HelpEntry{.keys = Text::GestureCtrlHold, .action = Text::GestureCtrlTransform},
};
constexpr std::array kHelpSelect = {
    HelpEntry{.keys = Text::GestureLeftDrag, .action = Text::GestureSelect},
    HelpEntry{.keys = Text::GestureCtrlHold, .action = Text::GestureCtrlTransform},
};
constexpr std::array kHelpLasso = {
    HelpEntry{.keys = Text::GestureLeftDrag, .action = Text::GestureLasso},
    HelpEntry{.keys = Text::GestureCtrlHold, .action = Text::GestureCtrlTransform},
};
constexpr std::array kHelpEyedropper = {
    HelpEntry{.keys = Text::GestureLeftDrag, .action = Text::GestureEyedropper},
    HelpEntry{.keys = Text::GestureCtrlHold, .action = Text::GestureCtrlTransform},
};
constexpr std::array kHelpExportZone = {
    HelpEntry{.keys = Text::GestureLeftDrag, .action = Text::GestureExportZoneCreate},
    HelpEntry{.keys = Text::GestureDragInside, .action = Text::GestureExportZoneMove},
    HelpEntry{.keys = Text::GestureDragHandle, .action = Text::GestureExportZoneResize},
    HelpEntry{.keys = Text::GestureShiftDragCorner, .action = Text::GestureTransformRatio},
};
constexpr std::array kHelpRuler = {
    HelpEntry{.keys = Text::GestureLeftDrag, .action = Text::GestureRulerCreate},
    HelpEntry{.keys = Text::GestureDragInside, .action = Text::GestureRulerMove},
    HelpEntry{.keys = Text::GestureDragHandle, .action = Text::GestureRulerHandle},
    HelpEntry{.keys = Text::GestureShiftDragCorner, .action = Text::GestureRulerAngleSnap},
};
constexpr std::array kHelpTransform = {
    HelpEntry{.keys = Text::GestureDragInside, .action = Text::GestureTransformMove},
    HelpEntry{.keys = Text::GestureDragHandle, .action = Text::GestureTransformScale},
    HelpEntry{.keys = Text::GestureShiftDragCorner, .action = Text::GestureTransformRatio},
    HelpEntry{.keys = Text::GestureCtrlDragHandle, .action = Text::GestureTransformDistort},
    HelpEntry{.keys = Text::GestureDragOutside, .action = Text::GestureTransformRotate},
    HelpEntry{.keys = Text::GestureAlt, .action = Text::GestureTransformSnap},
};
constexpr std::array kHelpStroke = {HelpEntry{.keys = Text::GestureRelease, .action = Text::GestureFinishStroke}};
constexpr std::array kHelpNavigate = {
    HelpEntry{.keys = Text::GestureLeftDrag, .action = Text::GesturePan},
    HelpEntry{.keys = Text::GestureCtrlDrag, .action = Text::GestureZoom},
    HelpEntry{.keys = Text::GestureShiftDrag, .action = Text::GestureRotate},
    HelpEntry{.keys = Text::GestureAlt, .action = Text::GestureSnapView},
    HelpEntry{.keys = Text::GestureRightDrag, .action = Text::GesturePan},
    HelpEntry{.keys = Text::GestureWheel, .action = Text::GestureZoomPointer},
    HelpEntry{.keys = Text::GestureRightDragWheel, .action = Text::GestureRotatePointer},
};
constexpr std::array kHelpAdjust = {
    HelpEntry{.keys = Text::GestureMove, .action = Text::GestureAdjustMove},
    HelpEntry{.keys = Text::GestureShift, .action = Text::GestureSlower},
    HelpEntry{.keys = Text::GestureAlt, .action = Text::GestureSnapValue},
    HelpEntry{.keys = Text::GestureKeep, .action = Text::GestureKeepValue},
    HelpEntry{.keys = Text::GestureCancel, .action = Text::GestureRestore},
};

enum struct HelpBindings : std::uint8_t {
    None,
    All,
    Layers,    // layer.*
    NotLayers, // neither layer.* nor transform.*
    Transform, // transform.*
};

// The gestures, then the bindings of `context` that `which` picks, as the keymap has them.
void HelpTable(const char* id, std::span<const HelpEntry> gestures, ActionContext context,
               HelpBindings which) noexcept {
    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg)) {
        return;
    }
    const auto row = [](const char* keys, const char* action) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(keys);
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(action);
    };
    for (const HelpEntry& entry : gestures) {
        row(TextGet(entry.keys), TextGet(entry.action));
    }
    const KeymapState& keymap = gAppState.keymap;
    for (std::size_t i = 0; i < keymap.bindings.size() && which != HelpBindings::None; ++i) {
        const KeyBinding& binding = keymap.bindings[i];
        const ActionInfo& info = kActions[std::to_underlying(binding.action)];
        const bool layer = std::string_view(info.name).starts_with("layer.");
        const bool transform = std::string_view(info.name).starts_with("transform.");
        if (binding.context != context || (which == HelpBindings::Layers && !layer)
            || (which == HelpBindings::NotLayers && (layer || transform))
            || (which == HelpBindings::Transform && !transform)) {
            continue;
        }
        if (info.argName) {
            std::array<char, 256> action{};
            std::format_to_n(action.data(), action.size() - 1, "{} {}", TextAction(binding.action), binding.arg);
            row(keymap.keys[i].c_str(), action.data());
        } else {
            row(keymap.keys[i].c_str(), TextAction(binding.action));
        }
    }
    ImGui::EndTable();
}

// Tips for what the user is doing right now: adjusting the brush, navigating, stroking, or else the current tool. The
// bindings that work everywhere and the layer ones follow, folded.
void HelpWindow(Window window, const ToolsState& tools) noexcept {
    ZoneScopedN("HelpWindow");
    ImGui::SetNextWindowSize(ImVec2(420.0f, 360.0f), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(TextLabel(Text::Help), &gUiState.helpShown[window])) {
        ImGui::End();
        return;
    }
    const AppState& app = gAppState;
    constexpr std::array kAdjustTexts = {Text::HelpAdjustRadius, Text::HelpAdjustRadius, Text::HelpAdjustOpacity,
                                         Text::HelpAdjustHardness, Text::HelpAdjustLayerOpacity};
    if (app.brushAdjust.mode != BrushAdjustMode::None) {
        ImGui::TextUnformatted(TextGet(kAdjustTexts[std::to_underlying(app.brushAdjust.mode)]));
        HelpTable("adjust", kHelpAdjust, ActionContext::Global, HelpBindings::None);
    } else if (app.spaceDown || app.navigate.mode != NavigateMode::None) {
        ImGui::TextUnformatted(TextGet(Text::HelpNavigating));
        HelpTable("navigate", kHelpNavigate, ActionContext::Navigate, HelpBindings::All);
    } else if (AppTransforming()) {
        ImGui::TextUnformatted(TextGet(Text::HelpTransforming));
        HelpTable("transform", kHelpTransform, ActionContext::Canvas, HelpBindings::Transform);
    } else if (app.stroke.canvas != kCanvasInvalid && !app.stroke.ended) {
        Text title = app.stroke.mode == StrokeMode::Erase ? Text::HelpErasing : Text::HelpPainting;
        if (app.stroke.shape == StrokeShape::Rect || app.stroke.shape == StrokeShape::Lasso) {
            title = Text::HelpSelecting;
        }
        ImGui::TextUnformatted(TextGet(title));
        HelpTable("stroke", kHelpStroke, ActionContext::Global, HelpBindings::None);
    } else {
        Text title = Text::HelpPaintBrush;
        std::span<const HelpEntry> gestures = kHelpPaint;
        if (AppEyedropperActive()) {
            title = Text::HelpEyedropper;
            gestures = kHelpEyedropper;
        } else if (ToolCurrent(tools).target == ToolTarget::Layer && ToolCurrent(tools).blendMode == BlendMode::Erase) {
            title = Text::HelpEraser;
            gestures = kHelpErase;
        } else if (ToolCurrent(tools).target == ToolTarget::Selection && ToolCurrent(tools).shape == ToolShape::Box) {
            title = Text::HelpSelect;
            gestures = kHelpSelect;
        } else if (ToolCurrent(tools).target == ToolTarget::Selection) {
            title = Text::HelpLasso;
            gestures = kHelpLasso;
        } else if (ToolCurrent(tools).target == ToolTarget::ExportZone) {
            title = Text::HelpExportZone;
            gestures = kHelpExportZone;
        } else if (ToolCurrent(tools).target == ToolTarget::Ruler) {
            title = Text::HelpRuler;
            gestures = kHelpRuler;
        }
        ImGui::TextUnformatted(TextGet(title));
        HelpTable("tool", gestures, ActionContext::Canvas, HelpBindings::NotLayers);
    }
    ImGui::Spacing();
    if (ImGui::CollapsingHeader(TextLabel(Text::HelpGeneral))) {
        HelpTable("general", {}, ActionContext::Global, HelpBindings::All);
    }
    if (ImGui::CollapsingHeader(TextLabel(Text::HelpLayers))) {
        HelpTable("layers", {}, ActionContext::Canvas, HelpBindings::Layers);
    }
    if (ImGui::CollapsingHeader(TextLabel(Text::HelpAbout))) {
        ImGui::Text("Midori v%s", MIDORI_VERSION_STRING);
        ImGui::TextDisabled("Third-party libraries used by Midori:");
        struct CreditEntry {
            const char* name;
            const char* license;
            const char* role;
        };
        constexpr std::array<CreditEntry, 9> kCredits = {{
            {"Dear ImGui", "MIT", "User interface"},
            {"DirectX-Headers", "MIT", "Direct3D 12 headers"},
            {"FreeType", "FTL", "Font rasterization"},
            {"libmdbx", "Apache 2.0", "Canvas & cache storage"},
            {"nlohmann/json", "MIT", "Preferences & localization"},
            {"QOI", "MIT", "Fast lossless tile compression"},
            {"spdlog", "MIT", "Logging"},
            {"Tracy Profiler", "BSD-3", "Performance profiling (dev)"},
            {"Wintab SDK", "Wacom", "Pen tablet input"},
        }};
        if (ImGui::BeginTable("credits", 3, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
            for (const CreditEntry& c : kCredits) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(c.name);
                ImGui::TableNextColumn();
                ImGui::TextDisabled("%s", c.license);
                ImGui::TableNextColumn();
                ImGui::TextDisabled("%s", c.role);
            }
            ImGui::EndTable();
        }
        ImGui::Spacing();
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled(
            "Portions of this software are copyright (c) The FreeType Project (www.freetype.org). All rights reserved. "
            "See THIRD_PARTY_LICENSES.txt for full notices.");
        ImGui::PopTextWrapPos();
    }
    ImGui::End();
}

// Every action without an argument, the tools, the window's canvas layers and the recent files that match
// the query: those that would run first, then the best match, then the most recently run.
void SearchEntriesBuild(Window window) noexcept {
    ZoneScopedN("SearchEntriesBuild");
    const AppState& app = gAppState;
    const std::string_view query(gUiState.searchQuery[window].data());
    std::vector<SearchEntry>& entries = gUiState.searchEntries[window];
    entries.clear();
    const auto add = [&](ActionId action, std::uint32_t arg, std::string_view label) {
        const ActionInfo& info = kActions[std::to_underlying(action)];
        // English too, so a name read in a tutorial finds it in any language.
        std::array<char, 1024> haystack{};
        const auto end = std::format_to_n(haystack.data(), haystack.size() - 1, "{} {} {} {}", info.name, label,
                                          TextAction(action), info.description)
                             .out;
        const float score = FuzzyScoreTerms(query, std::string_view(haystack.data(), end));
        if (score != kFuzzyNone) {
            SearchEntry entry{.label = {},
                              .arg = arg,
                              .score = score,
                              .action = action,
                              .blocked = ActionBlocked(window, action, arg)};
            std::format_to_n(entry.label.data(), entry.label.size() - 1, "{}", label);
            entries.push_back(entry);
        }
    };
    for (std::size_t i = 0; i < kActions.size(); ++i) {
        if (!kActions[i].argName) {
            add(static_cast<ActionId>(i), 0, {});
        }
    }
    for (const ToolState& tool : app.tools.library) {
        add(ActionId::ToolSelect, tool.id, tool.name.data());
    }
    for (const CanvasViewState& tab : app.canvasViews) {
        if (tab.id != kCanvasViewInvalid && tab.window == window) {
            add(ActionId::ViewActivate, tab.id, AppCanvasTitle(tab.canvas));
        }
    }
    if (const CanvasView view = AppWindowView(window); view != kCanvasViewInvalid) {
        const CanvasState& canvas = app.canvases[app.canvasViews[view].canvas];
        for (const Layer layer : canvas.layersOrder) {
            if (!HasAnyFlag(canvas.layers[layer].flags, LayerFlags::Internal)) {
                add(ActionId::LayerActivate, layer, canvas.layerNames[layer].data());
            }
        }
        for (std::uint32_t tag = 0; tag < kTagMax; ++tag) {
            if ((canvas.tags & (std::uint64_t{1} << tag)) != 0) {
                add(ActionId::TagSelect, tag, canvas.tagNames[tag].data());
                add(ActionId::TagDelete, tag, canvas.tagNames[tag].data());
            }
        }
        for (const ExportZone& zone : canvas.exportZones) {
            const std::string label = ExportZoneLabel(zone);
            add(ActionId::ExportZoneExport, zone.id, label);
            add(ActionId::ExportZoneFocus, zone.id, label);
            add(ActionId::ExportZoneDelete, zone.id, label);
        }
    }
    for (std::size_t i = 0; i < app.recentFiles.size(); ++i) {
        add(ActionId::CanvasOpenRecent, static_cast<std::uint32_t>(i), PathUtf8(app.recentFiles[i].filename()));
    }
    add(ActionId::SettingsLanguage, 0, TextGet(Text::LanguageSystem));
    for (const LanguageInfo& language : kLanguages) {
        add(ActionId::SettingsLanguage, language.id, language.name);
    }
    for (std::size_t i = 0; i < kSelectionOpTexts.size(); ++i) {
        add(ActionId::SelectionOp, static_cast<std::uint32_t>(i), TextGet(kSelectionOpTexts[i]));
    }
    for (std::size_t i = 0; i < kFilterTexts.size(); ++i) {
        add(ActionId::SettingsCanvasFilter, static_cast<std::uint32_t>(i), TextGet(kFilterTexts[i]));
    }
    const auto recency = [&](ActionId action) {
        return std::ranges::find(app.recentActions, action) - app.recentActions.begin();
    };
    std::ranges::stable_sort(entries, [&](const SearchEntry& a, const SearchEntry& b) {
        if ((a.blocked == Text::Count_) != (b.blocked == Text::Count_)) {
            return a.blocked == Text::Count_;
        }
        if (a.score != b.score) {
            return a.score > b.score;
        }
        return recency(a.action) < recency(b.action);
    });
}

// F1: a query field over the matching entries, each shown as keybinds.json names it, what it does and its keys. Up and
// Down pick, Enter or a click runs, Escape or a click elsewhere closes. An auto-sized window is hidden its first frame,
// so the field is focused until it is active rather than only while the window appears.
void SearchWindow(Window window) noexcept {
    ZoneScopedN("SearchWindow");
    constexpr int kRowsShown = 12;
    constexpr int kEntriesMax = 100;
    const ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.12f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(std::max(io.DisplaySize.x * 0.5f, 320.0f), 0.0f), ImGuiCond_Always);
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize
                                      | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings
                                      | ImGuiWindowFlags_AlwaysAutoResize;
    bool& focus = gUiState.searchFocus[window];
    if (focus) {
        ImGui::SetNextWindowFocus();
    }
    bool close = false;
    if (ImGui::Begin("###search", nullptr, kFlags)) {
        std::array<char, 128>& query = gUiState.searchQuery[window];
        int& selected = gUiState.searchSelected[window];
        if (focus) {
            ImGui::SetKeyboardFocusHere();
        }
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::InputTextWithHint("##query", TextGet(Text::SearchHint), query.data(), query.size())) {
            selected = 0;
        }
        if (ImGui::IsItemActive()) {
            focus = false;
        }
        SearchEntriesBuild(window);
        const std::vector<SearchEntry>& entries = gUiState.searchEntries[window];
        const int count = std::min(static_cast<int>(entries.size()), kEntriesMax);
        const bool down = ImGui::IsKeyPressed(ImGuiKey_DownArrow);
        const bool up = ImGui::IsKeyPressed(ImGuiKey_UpArrow);
        selected = std::clamp(selected + (down ? 1 : 0) - (up ? 1 : 0), 0, std::max(count - 1, 0));
        int run = ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter) ? selected : -1;

        const float height = ImGui::GetTextLineHeightWithSpacing() * static_cast<float>(std::min(count, kRowsShown));
        if (count > 0
            && ImGui::BeginTable("results", 3, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg, ImVec2(0.0f, height))) {
            ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableSetupColumn("description", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("keys", ImGuiTableColumnFlags_WidthFixed);
            for (int i = 0; i < count; ++i) {
                const SearchEntry& entry = entries[static_cast<std::size_t>(i)];
                const ActionInfo& info = kActions[std::to_underlying(entry.action)];
                const bool blocked = entry.blocked != Text::Count_;
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::BeginDisabled(blocked);
                ImGui::PushID(i);
                std::array<char, 128> name{};
                if (info.argName) {
                    std::format_to_n(name.data(), name.size() - 1, "{}({})", info.name, entry.arg);
                } else {
                    std::format_to_n(name.data(), name.size() - 1, "{}", info.name);
                }
                if (ImGui::Selectable(name.data(), i == selected, ImGuiSelectableFlags_SpanAllColumns)) {
                    run = i;
                }
                if (i == selected && (down || up)) {
                    ImGui::SetScrollHereY();
                }
                ImGui::PopID();
                ImGui::TableNextColumn();
                const char* description = blocked ? TextGet(entry.blocked) : TextAction(entry.action);
                if (entry.label[0] == '\0') {
                    ImGui::TextUnformatted(description);
                } else {
                    ImGui::Text("%s  %s", entry.label.data(), description);
                }
                ImGui::TableNextColumn();
                ImGui::TextDisabled("%s", BindingKeys(entry.action, entry.arg));
                ImGui::EndDisabled();
            }
            ImGui::EndTable();
        }
        if (run >= 0 && run < count && entries[static_cast<std::size_t>(run)].blocked == Text::Count_) {
            const SearchEntry& entry = entries[static_cast<std::size_t>(run)];
            ActionRequestPush(window, entry.action, entry.arg);
            close = true;
        }
        // A click inside makes its item active, the scrollbar too, which would otherwise count as not hovered.
        close = close || ImGui::IsKeyPressed(ImGuiKey_Escape)
             || (ImGui::IsMouseClicked(ImGuiMouseButton_Left)
                 && !ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows
                                            | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem));
    }
    ImGui::End();
    if (close) {
        gUiState.searchShown[window] = false;
    }
}

// While a key sequence waits for its next chord, in the bottom left corner: the bindings it may still become.
void WhichKeyOverlay(const WindowState& windowState) noexcept {
    const KeymapState& keymap = gAppState.keymap;
    if (keymap.pendingLength == 0) {
        return;
    }
    const float margin = 8.0f * windowState.dpiScale;
    ImGui::SetNextWindowPos(ImVec2(margin, ImGui::GetIO().DisplaySize.y - margin), ImGuiCond_Always,
                            ImVec2(0.0f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.85f);
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize
                                      | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing
                                      | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
    if (ImGui::Begin("###whichKey", nullptr, kFlags) && ImGui::BeginTable("next", 2, ImGuiTableFlags_SizingFixedFit)) {
        for (std::size_t i = 0; i < keymap.bindings.size(); ++i) {
            const KeyBinding& binding = keymap.bindings[i];
            if (!KeymapContinues(keymap, binding)) {
                continue;
            }
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(keymap.keys[i].c_str());
            ImGui::TableNextColumn();
            if (kActions[std::to_underlying(binding.action)].argName) {
                ImGui::Text("%s %u", TextAction(binding.action), binding.arg);
            } else {
                ImGui::TextUnformatted(TextAction(binding.action));
            }
        }
        ImGui::EndTable();
    }
    ImGui::End();
}

// ScaleAllSizes is not reversible, so a DPI change rebuilds the style from the defaults.
void ApplyDpiScale(float dpiScale) noexcept {
    ZoneScopedN("ApplyDpiScale");
    ImGuiStyle style{};
    ImGui::StyleColorsDark(&style);
    style.ScaleAllSizes(dpiScale);
    // Keep every UI border and separator at most 1 physical pixel, even on HiDPI monitors.
    style.WindowBorderSize = std::min(style.WindowBorderSize, 1.0f);
    style.ChildBorderSize = std::min(style.ChildBorderSize, 1.0f);
    style.PopupBorderSize = std::min(style.PopupBorderSize, 1.0f);
    style.FrameBorderSize = std::min(style.FrameBorderSize, 1.0f);
    style.ImageBorderSize = std::min(style.ImageBorderSize, 1.0f);
    style.TabBorderSize = std::min(style.TabBorderSize, 1.0f);
    style.TabBarBorderSize = std::min(style.TabBarBorderSize, 1.0f);
    style.TabBarOverlineSize = std::min(style.TabBarOverlineSize, 1.0f);
    style.DragDropTargetBorderSize = std::min(style.DragDropTargetBorderSize, 1.0f);
    style.SeparatorSize = std::min(style.SeparatorSize, 1.0f);
    style.SeparatorTextBorderSize = std::min(style.SeparatorTextBorderSize, 1.0f);
    style.DockingSeparatorSize = std::min(style.DockingSeparatorSize, 1.0f);
    style.FontSizeBase = kFontSize;
    style.FontScaleDpi = dpiScale;
    ImGui::GetStyle() = style;
}

[[nodiscard]] std::vector<std::byte> FontRead(FontScript script) noexcept {
    const auto path = PlatformFontPath(script);
    if (!path) {
        return {};
    }
    std::ifstream file(*path, std::ios::binary | std::ios::ate);
    const std::streamoff size = file ? static_cast<std::streamoff>(file.tellg()) : -1;
    if (size <= 0) {
        MIDORI_LOG_WARN("font {} not read", PathUtf8(*path));
        return {};
    }
    std::vector<std::byte> data(static_cast<std::size_t>(size));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(size))) {
        MIDORI_LOG_WARN("font {} not read", PathUtf8(*path));
        return {};
    }
    return data;
}

void FontsAdd(ImFontAtlas& atlas) noexcept {
    ImFontConfig config;
    config.FontDataOwnedByAtlas = false;
    if (gUiState.fontLatin.empty()) {
        atlas.AddFontDefault();
    } else {
        atlas.AddFontFromMemoryTTF(gUiState.fontLatin.data(), static_cast<int>(gUiState.fontLatin.size()), 0.0f,
                                   &config);
    }
    if (!gUiState.fontJapanese.empty()) {
        config.MergeMode = true;
        atlas.AddFontFromMemoryTTF(gUiState.fontJapanese.data(), static_cast<int>(gUiState.fontJapanese.size()), 0.0f,
                                   &config);
    }
    if (!gUiState.fontIcons.empty()) {
        config.MergeMode = true;
        atlas.AddFontFromMemoryTTF(gUiState.fontIcons.data(), static_cast<int>(gUiState.fontIcons.size()), 0.0f,
                                   &config);
    }
}

} // namespace

void UiFontsLoad() noexcept {
    ZoneScopedN("UiFontsLoad");
    gUiState.fontLatin = FontRead(FontScript::Latin);
    gUiState.fontJapanese = FontRead(FontScript::Japanese);
    gUiState.fontIcons = FontRead(FontScript::Icons);
    if (gUiState.fontLatin.empty()) {
        MIDORI_LOG_WARN("no UI font installed, Dear ImGui's used");
    }
    if (gUiState.fontJapanese.empty()) {
        MIDORI_LOG_WARN("no Japanese font installed, kana and kanji not shown");
    }
    if (gUiState.fontIcons.empty()) {
        MIDORI_LOG_WARN("no Windows UI icon font installed, toolbar icons not shown");
    }
}

Result<ImGuiContext*> UiWindowInit(Window window) noexcept {
    ZoneScopedN("UiWindowInit");
    MIDORI_ASSERT(window < kWindowMax && !gUiState.contexts[window], "UiWindowInit: window {} taken", window);
    const auto state = WindowGetState(window);
    if (!state) {
        return std::unexpected(state.error());
    }
    const auto hwnd = WindowGetNativeHandle(window);
    if (!hwnd) {
        return std::unexpected(hwnd.error());
    }

    ImGuiContext* context = ImGui::CreateContext();
    ImGui::SetCurrentContext(context);
    ImGuiIO& io = ImGui::GetIO();
    // Every context would write the same imgui.ini.
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    // Its windows open where the preferences keep them instead, docked or not.
    ImGui::LoadIniSettingsFromMemory(gUiState.preferences.imguiSettings.data(),
                                     gUiState.preferences.imguiSettings.size());
    io.BackendPlatformName = "midori";
    io.BackendFlags |= ImGuiBackendFlags_HasMouseCursors;
    // No keyboard navigation: Space would press the focused widget instead of navigating the canvas.
    // imgui.cpp's default Win32 IME handler places the candidate window over this handle.
    ImGui::GetMainViewport()->PlatformHandleRaw = *hwnd;
    FontsAdd(*io.Fonts);
    ApplyDpiScale(state->dpiScale);

    gUiState.contexts[window] = context;
    gUiState.frameTimes[window] = 0;
    gUiState.tileAtlasShown[window] = false;
    gUiState.tileAtlasIndex[window] = 0;
    gUiState.tileCellsShown[window] = false;
    gUiState.statisticsShown[window] = false;
    gUiState.imguiMetricsShown[window] = false;
    gUiState.hidden[window] = gUiState.preferences.hidden;
    gUiState.helpShown[window] = gUiState.preferences.helpShown;
    gUiState.menuBarShown[window] = gUiState.preferences.menuBarShown;
    gUiState.viewShown[window] = gUiState.preferences.viewShown;
    gUiState.toolShown[window] = gUiState.preferences.toolShown;
    gUiState.toolbarShown[window] = gUiState.preferences.toolbarShown;
    gUiState.toolsShown[window] = gUiState.preferences.toolsShown;
    gUiState.toolRenaming[window] = 0;
    gUiState.layersShown[window] = gUiState.preferences.layersShown;
    gUiState.tagsShown[window] = gUiState.preferences.tagsShown;
    gUiState.exportZonesShown[window] = gUiState.preferences.exportZonesShown;
    gUiState.colorShown[window] = gUiState.preferences.colorShown;
    gUiState.settingsShown[window] = false;
    gUiState.layerFoldersClosed[window].clear();
    gUiState.layerRenaming[window] = -1;
    gUiState.tagRenaming[window] = -1;
    gUiState.exportZonePathId[window] = 0;
    gUiState.exportZonePath[window] = {};
    return context;
}

bool UiWantsFrame(Window window) noexcept {
    if (window >= kWindowMax || !gUiState.contexts[window]) {
        return false;
    }
    ImGui::SetCurrentContext(gUiState.contexts[window]);
    return ImGui::GetIO().WantTextInput
        || std::chrono::steady_clock::now().time_since_epoch().count() < gUiState.settleUntil[window];
}

void UiWindowTerminate(Window window) noexcept {
    ZoneScopedN("UiWindowTerminate");
    if (window >= kWindowMax || !gUiState.contexts[window]) {
        return;
    }
    ImGui::DestroyContext(gUiState.contexts[window]);
    gUiState.contexts[window] = nullptr;
    gUiState.frameTimes[window] = 0;
}

bool UiEvent(const Event& event) noexcept {
    ZoneScopedN("UiEvent");
    const Window window = EventWindow(event);
    if (window >= kWindowMax || !gUiState.contexts[window]) {
        return false;
    }
    gUiState.settleUntil[window] =
        (std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(kUiSettle))
            .time_since_epoch()
            .count();
    GraphicsWindowRequestFrame(window);
    ImGui::SetCurrentContext(gUiState.contexts[window]);
    ImGuiIO& io = ImGui::GetIO();

    switch (event.type) {
        case EventType::WindowResize:
            ApplyDpiScale(event.windowResize.dpiScale);
            return false;
        case EventType::WindowFocus:
            if (!event.windowFocus.focused) {
                gUiState.layerRenaming[window] = -1;
                gUiState.toolRenaming[window] = 0;
                gUiState.tagRenaming[window] = -1;
                gUiState.searchShown[window] = false;
            }
            io.AddFocusEvent(event.windowFocus.focused);
            return false;
        case EventType::WindowClose:
        case EventType::WindowDestroy:
            return false;
        case EventType::Key: {
            // ImGui repeats held keys itself.
            if (event.key.inputState == InputState::Hold) {
                return io.WantCaptureKeyboard;
            }
            const KeyMod mods = event.key.keyMods;
            io.AddKeyEvent(ImGuiMod_Ctrl, HasAnyFlag(mods, KeyMod::Ctrl));
            io.AddKeyEvent(ImGuiMod_Shift, HasAnyFlag(mods, KeyMod::Shift));
            io.AddKeyEvent(ImGuiMod_Alt, HasAnyFlag(mods, KeyMod::Alt));
            io.AddKeyEvent(ImGuiMod_Super, HasAnyFlag(mods, KeyMod::Super));
            if (const ImGuiKey key = ImGuiKeyFromKey(event.key.key); key != ImGuiKey_None) {
                io.AddKeyEvent(key, event.key.inputState == InputState::Press);
            }
            return io.WantCaptureKeyboard;
        }
        case EventType::Text:
            io.AddInputCharacter(static_cast<unsigned int>(event.text.codepoint));
            return io.WantTextInput;
        case EventType::Button:
            if (const ImGuiMouseButton button = ImGuiButtonFromButton(event.button.button); button >= 0) {
                io.AddMouseSourceEvent(ImGuiSourceFromDevice(event.button.device));
                io.AddMouseButtonEvent(button, event.button.inputState == InputState::Press);
            }
            return io.WantCaptureMouse;
        case EventType::Pointer:
            io.AddMouseSourceEvent(ImGuiSourceFromDevice(event.pointer.device));
            io.AddMousePosEvent(event.pointer.posX, event.pointer.posY);
            return io.WantCaptureMouse;
        case EventType::Wheel:
            io.AddMouseSourceEvent(ImGuiSourceFromDevice(event.wheel.device));
            io.AddMouseWheelEvent(-event.wheel.deltaX, event.wheel.deltaY);
            return io.WantCaptureMouse;
        case EventType::Unknown:
            break;
    }
    return false;
}

std::optional<WindowCursor> UiCursor(Window window) noexcept {
    if (window >= kWindowMax || !gUiState.contexts[window]) {
        return std::nullopt;
    }
    ImGui::SetCurrentContext(gUiState.contexts[window]);
    if (!ImGui::GetIO().WantCaptureMouse) {
        return std::nullopt;
    }
    switch (ImGui::GetMouseCursor()) {
        case ImGuiMouseCursor_None:
            return WindowCursor::None;
        case ImGuiMouseCursor_TextInput:
            return WindowCursor::Text;
        case ImGuiMouseCursor_ResizeAll:
            return WindowCursor::Move;
        case ImGuiMouseCursor_ResizeNS:
            return WindowCursor::ResizeNS;
        case ImGuiMouseCursor_ResizeEW:
            return WindowCursor::ResizeEW;
        case ImGuiMouseCursor_ResizeNESW:
            return WindowCursor::ResizeNESW;
        case ImGuiMouseCursor_ResizeNWSE:
            return WindowCursor::ResizeNWSE;
        case ImGuiMouseCursor_Hand:
            return WindowCursor::Hand;
        case ImGuiMouseCursor_NotAllowed:
            return WindowCursor::NotAllowed;
        default:
            return WindowCursor::Arrow;
    }
}

// Each pane's tab strip once it has two tabs, and the handles between the sides of each split. Behind every other UI
// window: they never come to the front.
void PanesDraw(Window window, const WindowState& windowState) noexcept {
    ZoneScopedN("PanesDraw");
    WindowLayout& layout = gAppState.layouts[window];
    constexpr ImGuiWindowFlags kChrome = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove
                                       | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking
                                       | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNav
                                       | ImGuiWindowFlags_NoFocusOnAppearing;
    // Opaque: what the window leaves transparent shows the desktop.
    const auto opaque = [](ImGuiCol color) {
        ImVec4 value = ImGui::GetStyleColorVec4(color);
        value.w = 1.0f;
        return value;
    };
    // Around panes that leave part of the client area, under the docked panels, what no view covers.
    if (const CanvasViewRect& root = layout.nodes[0].rect;
        root.x > 0 || root.y > 0 || root.width < windowState.width || root.height < windowState.height) {
        ImDrawList* background = ImGui::GetBackgroundDrawList();
        const ImU32 fill = ImGui::GetColorU32(opaque(ImGuiCol_WindowBg));
        const auto left = static_cast<float>(root.x);
        const auto top = static_cast<float>(root.y);
        const auto right = static_cast<float>(root.x + root.width);
        const auto bottom = static_cast<float>(root.y + root.height);
        const auto width = static_cast<float>(windowState.width);
        const auto height = static_cast<float>(windowState.height);
        background->AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(width, top), fill);
        background->AddRectFilled(ImVec2(0.0f, bottom), ImVec2(width, height), fill);
        background->AddRectFilled(ImVec2(0.0f, top), ImVec2(left, bottom), fill);
        background->AddRectFilled(ImVec2(right, top), ImVec2(width, bottom), fill);
    }
    const float strip = std::round(kLayoutTabStripDips * windowState.dpiScale);
    const bool gestureActive =
        (gAppState.stroke.canvas != kCanvasInvalid && !gAppState.stroke.ended)
        || gAppState.navigate.mode != NavigateMode::None || gAppState.brushAdjust.mode != BrushAdjustMode::None
        || gAppState.transform.drag != TransformDrag::None || gAppState.tagDrag.view != kCanvasViewInvalid
        || gAppState.exportZoneDrag.mode != ExportZoneDragMode::None
        || gAppState.rulerDrag.mode != RulerDragMode::None
        || gAppState.eyedropper.view != kCanvasViewInvalid;
    const ImVec2 mouse = ImGui::GetMousePos();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, opaque(ImGuiCol_WindowBg));
    for (std::uint8_t i = 0; i < layout.count; ++i) {
        const LayoutNode& node = layout.nodes[i];
        ImGui::PushID(i);
        if (node.split == LayoutSplit::None) {
            std::array<CanvasView, kCanvasViewMax> tabs{};
            const std::uint32_t count = AppPaneTabs(window, i, tabs);
            // Auto-hide the tab strip unless the pointer is in the top reveal zone and no stroke/drag is active.
            const bool inStrip =
                !gestureActive && windowState.hovered && ImGui::IsMousePosValid()
                && mouse.x >= static_cast<float>(node.rect.x)
                && mouse.x < static_cast<float>(node.rect.x + node.rect.width)
                && mouse.y >= static_cast<float>(node.rect.y)
                && mouse.y < static_cast<float>(node.rect.y) + strip;
            if (count > 1 && inStrip) {
                ImGui::SetNextWindowPos(ImVec2(static_cast<float>(node.rect.x), static_cast<float>(node.rect.y)));
                ImGui::SetNextWindowSize(ImVec2(static_cast<float>(node.rect.width), strip));
                ImGui::SetNextWindowBgAlpha(0.0f);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(ImGui::GetStyle().FramePadding.x, 0.0f));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));
                ImGui::PushStyleVar(ImGuiStyleVar_TabRounding, 0.0f);
                ImGui::PushStyleVar(ImGuiStyleVar_TabBorderSize, 1.0f);
                ImGui::PushStyleVar(ImGuiStyleVar_TabBarBorderSize, 0.0f);
                ImVec4 tabBg = ImGui::GetStyleColorVec4(ImGuiCol_Tab);
                tabBg.w = 0.78f;
                ImVec4 tabActive = ImGui::GetStyleColorVec4(ImGuiCol_TabSelected);
                tabActive.w = 0.90f;
                ImVec4 tabHover = ImGui::GetStyleColorVec4(ImGuiCol_TabHovered);
                tabHover.w = 0.90f;
                ImGui::PushStyleColor(ImGuiCol_Tab, tabBg);
                ImGui::PushStyleColor(ImGuiCol_TabSelected, tabActive);
                ImGui::PushStyleColor(ImGuiCol_TabHovered, tabHover);
                const std::string name = std::format("##tabs{}", i);
                if (ImGui::Begin(name.c_str(), nullptr, kChrome | ImGuiWindowFlags_NoBackground)
                    && ImGui::BeginTabBar("##tabBar", ImGuiTabBarFlags_FittingPolicyScroll)) {
                    for (std::uint32_t t = 0; t < count; ++t) {
                        const CanvasView view = tabs[t];
                        const std::string label =
                            std::format("{}###view{}", AppCanvasTitle(gAppState.canvasViews[view].canvas), view);
                        bool open = true;
                        const bool shown = ImGui::BeginTabItem(label.c_str(), &open,
                                                               view == node.active ? ImGuiTabItemFlags_SetSelected
                                                                                   : ImGuiTabItemFlags_None);
                        const bool picked = ImGui::IsItemClicked(ImGuiMouseButton_Left);
                        open = open && !ImGui::IsItemClicked(ImGuiMouseButton_Middle);
                        if (shown) {
                            ImGui::EndTabItem();
                        }
                        if ((picked && view != node.active) || !open) {
                            ActionRequestPush(window, ActionId::ViewActivate, view);
                        }
                        if (!open) {
                            ActionRequestPush(window, ActionId::ViewClose);
                        }
                    }
                    ImGui::EndTabBar();
                }
                ImGui::End();
                ImGui::PopStyleColor(3);
                ImGui::PopStyleVar(5);
            }
            ImGui::PopID();
            continue;
        }
        const LayoutNode& first = layout.nodes[node.first];
        const bool columns = node.split == LayoutSplit::Columns;
        const ImVec2 pos =
            columns ? ImVec2(static_cast<float>(first.rect.x + first.rect.width), static_cast<float>(node.rect.y))
                    : ImVec2(static_cast<float>(node.rect.x), static_cast<float>(first.rect.y + first.rect.height));
        const auto gap = static_cast<float>(kLayoutSplitterPixels);
        const ImVec2 size = columns ? ImVec2(gap, static_cast<float>(node.rect.height))
                                    : ImVec2(static_cast<float>(node.rect.width), gap);
        if (size.x <= 0.0f || size.y <= 0.0f) {
            ImGui::PopID();
            continue;
        }
        // The line itself, then a handle wider than it over both sides, which the pointer can find.
        ImGui::GetBackgroundDrawList()->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y),
                                                      ImGui::GetColorU32(opaque(ImGuiCol_Separator)));
        const float grab = std::round(kLayoutSplitterGrabDips * windowState.dpiScale);
        const ImVec2 handlePos = columns ? ImVec2(pos.x - grab, pos.y) : ImVec2(pos.x, pos.y - grab);
        const ImVec2 handleSize =
            columns ? ImVec2(size.x + (grab * 2.0f), size.y) : ImVec2(size.x, size.y + (grab * 2.0f));
        ImGui::SetNextWindowPos(handlePos);
        ImGui::SetNextWindowSize(handleSize);
        ImGui::SetNextWindowBgAlpha(0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));
        const std::string name = std::format("##split{}", i);
        if (ImGui::Begin(name.c_str(), nullptr, kChrome)) {
            ImGui::InvisibleButton("##handle", handleSize);
            const bool active = ImGui::IsItemActive();
            if (active || ImGui::IsItemHovered()) {
                ImGui::SetMouseCursor(columns ? ImGuiMouseCursor_ResizeEW : ImGuiMouseCursor_ResizeNS);
                ImGui::GetWindowDrawList()->AddRectFilled(
                    pos, ImVec2(pos.x + size.x, pos.y + size.y),
                    ImGui::GetColorU32(opaque(active ? ImGuiCol_SeparatorActive : ImGuiCol_SeparatorHovered)));
            }
            const float room =
                (columns ? static_cast<float>(node.rect.width) : static_cast<float>(node.rect.height)) - gap;
            if (active && room > 0.0f) {
                const float along =
                    columns ? mouse.x - static_cast<float>(node.rect.x) : mouse.y - static_cast<float>(node.rect.y);
                layout.nodes[i].share = std::clamp((along - (gap * 0.5f)) / room, 0.05f, 0.95f);
            }
        }
        ImGui::End();
        ImGui::PopStyleVar(2);
        ImGui::PopID();
    }
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
}

// Floating live-preview Color Adjust window (Hue / Saturation / Contrast, Ctrl+U) operating on the active selection.
void ColorAdjustWindow(Window window) noexcept {
    if (!AppColorAdjusting() || gAppState.colorAdjust.mode != ColorAdjustMode::ColorTweak) {
        return;
    }
    const StrokeState& stroke = gAppState.stroke;
    if (stroke.view == kCanvasViewInvalid || gAppState.canvasViews[stroke.view].window != window) {
        return;
    }
    ZoneScopedN("ColorAdjustWindow");
    ImGui::SetNextWindowSize(ImVec2(300.0f, 0.0f), ImGuiCond_FirstUseEver);
    bool open = true;
    if (ImGui::Begin(TextLabel(Text::ColorAdjust), &open, ImGuiWindowFlags_AlwaysAutoResize)) {
        ColorAdjustParams params = stroke.colorAdjust;
        bool changed = false;

        changed |= ImGui::SliderFloat(TextLabel(Text::ColorAdjustHue), &params.hue, -180.0f, 180.0f, "%.1f\xC2\xB0",
                                      ImGuiSliderFlags_AlwaysClamp);
        float satPct = params.saturation * 100.0f;
        if (ImGui::SliderFloat(TextLabel(Text::ColorAdjustSaturation), &satPct, -100.0f, 100.0f, "%.0f%%",
                               ImGuiSliderFlags_AlwaysClamp)) {
            params.saturation = satPct / 100.0f;
            changed = true;
        }
        float lightPct = params.lightness * 100.0f;
        if (ImGui::SliderFloat(TextLabel(Text::ColorAdjustLightness), &lightPct, -100.0f, 100.0f, "%.0f%%",
                               ImGuiSliderFlags_AlwaysClamp)) {
            params.lightness = lightPct / 100.0f;
            changed = true;
        }
        float contrastPct = params.contrast * 100.0f;
        if (ImGui::SliderFloat(TextLabel(Text::ColorAdjustContrast), &contrastPct, -100.0f, 100.0f, "%.0f%%",
                               ImGuiSliderFlags_AlwaysClamp)) {
            params.contrast = contrastPct / 100.0f;
            changed = true;
        }

        if (changed) {
            StrokeColorAdjustTo(params);
        }

        ImGui::Separator();
        if (ImGui::Button(TextLabel(Text::Reset))) {
            StrokeColorAdjustTo(ColorAdjustParams{.mode = ColorAdjustMode::ColorTweak});
        }
        ImGui::SameLine();
        if (ImGui::Button(TextLabel(Text::ColorAdjustCancel))) {
            ActionRequestPush(window, ActionId::TransformCancel);
        }
        ImGui::SameLine();
        if (ImGui::Button(TextLabel(Text::ColorAdjustApply))) {
            ActionRequestPush(window, ActionId::TransformApply);
        }
    }
    ImGui::End();
    if (!open) {
        ActionRequestPush(window, ActionId::TransformCancel);
    }
}

// Floating live-preview Levels / Histogram / Bezier Curve window (Ctrl+L) operating on the active selection.
void LevelsWindow(Window window) noexcept {
    if (!AppColorAdjusting() || gAppState.colorAdjust.mode != ColorAdjustMode::Levels) {
        return;
    }
    const StrokeState& stroke = gAppState.stroke;
    if (stroke.view == kCanvasViewInvalid || gAppState.canvasViews[stroke.view].window != window) {
        return;
    }
    ZoneScopedN("LevelsWindow");
    bool open = true;
    if (ImGui::Begin(TextLabel(Text::ColorAdjustLevels), &open, ImGuiWindowFlags_AlwaysAutoResize)) {
        ColorAdjustParams params = stroke.colorAdjust;
        bool changed = false;

        // Channel toggles: R, G, B on by default, A off by default.
        ImGui::TextUnformatted(TextGet(Text::ColorAdjustChannels));
        ImGui::SameLine();
        const auto channelToggle = [&](const char* label, std::uint8_t bit, ImVec4 color) {
            bool on = (params.channels & bit) != 0;
            ImGui::PushStyleColor(ImGuiCol_CheckMark, color);
            if (ImGui::Checkbox(label, &on)) {
                params.channels = on ? static_cast<std::uint8_t>(params.channels | bit)
                                     : static_cast<std::uint8_t>(params.channels & ~bit);
                changed = true;
            }
            ImGui::PopStyleColor();
        };
        channelToggle("R##chR", kColorChannelR, ImVec4(1.0f, 0.35f, 0.35f, 1.0f));
        ImGui::SameLine();
        channelToggle("G##chG", kColorChannelG, ImVec4(0.35f, 0.95f, 0.45f, 1.0f));
        ImGui::SameLine();
        channelToggle("B##chB", kColorChannelB, ImVec4(0.40f, 0.65f, 1.0f, 1.0f));
        ImGui::SameLine();
        channelToggle("A##chA", kColorChannelA, ImVec4(0.90f, 0.90f, 0.90f, 1.0f));

        // Interactive Histogram + Bezier Curve editor.
        constexpr float kGap = 0.01f;
        const float side = ImGui::GetFontSize() * 14.0f;
        ImGui::InvisibleButton("##levelsCurve", ImVec2(side, side));
        const ImVec2 min = ImGui::GetItemRectMin();
        const ImVec2 max = ImGui::GetItemRectMax();
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        const CurvePoint at{
            .x = std::clamp((mouse.x - min.x) / side, 0.0f, 1.0f),
            .y = std::clamp((max.y - mouse.y) / side, 0.0f, 1.0f),
        };
        int hovered = -1;
        float nearest = ImGui::GetFontSize() * 0.65f;
        for (std::uint32_t i = 0; i < params.curve.count; ++i) {
            const float dist = std::hypot(min.x + (params.curve.points[i].x * side) - mouse.x,
                                          max.y - (params.curve.points[i].y * side) - mouse.y);
            if (dist < nearest) {
                nearest = dist;
                hovered = static_cast<int>(i);
            }
        }
        ImGuiStorage* storage = ImGui::GetStateStorage();
        const ImGuiID draggingId = ImGui::GetID("##levelsDragging");
        int dragging = storage->GetInt(draggingId, -1);
        if (ImGui::IsItemActivated()) {
            dragging = hovered;
            if (dragging < 0 && params.curve.count < kCurvePointsMax) {
                std::uint32_t next = 1;
                while (next < params.curve.count - 1 && params.curve.points[next].x < at.x) {
                    ++next;
                }
                if (at.x > params.curve.points[next - 1].x + kGap && at.x < params.curve.points[next].x - kGap) {
                    std::copy_backward(params.curve.points.begin() + next,
                                       params.curve.points.begin() + params.curve.count,
                                       params.curve.points.begin() + params.curve.count + 1);
                    params.curve.points[next] = at;
                    ++params.curve.count;
                    dragging = static_cast<int>(next);
                    changed = true;
                }
            }
        }
        if (ImGui::IsItemActive() && dragging >= 0 && static_cast<std::uint32_t>(dragging) < params.curve.count) {
            const auto i = static_cast<std::uint32_t>(dragging);
            CurvePoint& pt = params.curve.points[i];
            const float nextY = at.y;
            const float nextX = (i == 0)                       ? 0.0f
                              : (i == params.curve.count - 1)  ? 1.0f
                                                               : std::clamp(at.x, params.curve.points[i - 1].x + kGap,
                                                                            params.curve.points[i + 1].x - kGap);
            if (pt.x != nextX || pt.y != nextY) {
                pt.x = nextX;
                pt.y = nextY;
                changed = true;
            }
        } else {
            dragging = -1;
        }
        if (ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Right) && hovered > 0
            && hovered < static_cast<int>(params.curve.count) - 1) {
            std::copy(params.curve.points.begin() + hovered + 1, params.curve.points.begin() + params.curve.count,
                      params.curve.points.begin() + hovered);
            --params.curve.count;
            dragging = -1;
            changed = true;
        }
        storage->SetInt(draggingId, dragging);

        // Draw background, grid, diagonal guide, histogram, curve, and control points.
        ImDrawList* draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(min, max, ImGui::GetColorU32(ImGuiCol_FrameBg), ImGui::GetStyle().FrameRounding);
        for (int i = 1; i < 4; ++i) {
            const float t = static_cast<float>(i) / 4.0f;
            draw->AddLine(ImVec2(min.x + (t * side), min.y), ImVec2(min.x + (t * side), max.y),
                          ImGui::GetColorU32(ImGuiCol_Border));
            draw->AddLine(ImVec2(min.x, min.y + (t * side)), ImVec2(max.x, min.y + (t * side)),
                          ImGui::GetColorU32(ImGuiCol_Border));
        }
        draw->AddLine(ImVec2(min.x, max.y), ImVec2(max.x, min.y), IM_COL32(255, 255, 255, 35), 1.0f);

        const auto drawHist = [&](const std::array<std::uint32_t, 256>& bins, ImU32 color) {
            const std::uint32_t peak = *std::ranges::max_element(bins);
            if (peak == 0) {
                return;
            }
            const float invPeak = 1.0f / static_cast<float>(peak);
            const float binW = side / 256.0f;
            for (std::size_t b = 0; b < 256; ++b) {
                if (bins[b] == 0) {
                    continue;
                }
                const float h = std::sqrt(static_cast<float>(bins[b]) * invPeak) * (side * 0.92f);
                const float x0 = min.x + (static_cast<float>(b) * binW);
                draw->AddRectFilled(ImVec2(x0, max.y - h), ImVec2(x0 + std::max(binW, 1.0f), max.y), color);
            }
        };
        const ColorAdjustState& ca = gAppState.colorAdjust;
        if (params.channels == kColorChannelsRgb) {
            drawHist(ca.histLuma, IM_COL32(210, 215, 225, 95));
        } else {
            if ((params.channels & kColorChannelR) != 0) {
                drawHist(ca.histR, IM_COL32(235, 70, 70, 95));
            }
            if ((params.channels & kColorChannelG) != 0) {
                drawHist(ca.histG, IM_COL32(70, 220, 95, 95));
            }
            if ((params.channels & kColorChannelB) != 0) {
                drawHist(ca.histB, IM_COL32(80, 145, 245, 95));
            }
            if ((params.channels & kColorChannelA) != 0) {
                drawHist(ca.histA, IM_COL32(225, 225, 225, 85));
            }
        }

        constexpr int kSegments = 64;
        std::array<ImVec2, kSegments + 1> line{};
        for (int i = 0; i <= kSegments; ++i) {
            const float x = static_cast<float>(i) / static_cast<float>(kSegments);
            line[static_cast<std::size_t>(i)] =
                ImVec2(min.x + (x * side), max.y - (CurveEval(params.curve, x) * side));
        }
        draw->AddPolyline(line.data(), static_cast<int>(line.size()), ImGui::GetColorU32(ImGuiCol_PlotLines),
                          std::max(1.5f, ImGui::GetFontSize() / 9.0f), ImDrawFlags_None);
        for (std::uint32_t i = 0; i < params.curve.count; ++i) {
            const ImVec2 center(min.x + (params.curve.points[i].x * side),
                                max.y - (params.curve.points[i].y * side));
            const float r = ImGui::GetFontSize() * (static_cast<int>(i) == hovered || static_cast<int>(i) == dragging
                                                        ? 0.32f
                                                        : 0.25f);
            draw->AddCircleFilled(center, r, IM_COL32_WHITE);
            draw->AddCircle(center, r, ImGui::GetColorU32(ImGuiCol_SliderGrabActive), 0, 1.5f);
        }

        ImGui::PushTextWrapPos(side);
        ImGui::TextDisabled("%s", TextGet(Text::ColorAdjustLevelsTip));
        ImGui::PopTextWrapPos();

        if (changed) {
            StrokeColorAdjustTo(params);
        }

        ImGui::Separator();
        if (ImGui::Button(TextLabel(Text::Reset))) {
            StrokeColorAdjustTo(ColorAdjustParams{.mode = ColorAdjustMode::Levels, .channels = params.channels});
        }
        ImGui::SameLine();
        if (ImGui::Button(TextLabel(Text::ColorAdjustCancel))) {
            ActionRequestPush(window, ActionId::TransformCancel);
        }
        ImGui::SameLine();
        if (ImGui::Button(TextLabel(Text::ColorAdjustApply))) {
            ActionRequestPush(window, ActionId::TransformApply);
        }
    }
    ImGui::End();
    if (!open) {
        ActionRequestPush(window, ActionId::TransformCancel);
    }
}

void UiWindowFrame(Window window, Viewport* viewport, Color::Srgb* backgroundColor, ToolsState& tools) noexcept {
    ZoneScopedN("UiWindowFrame");
    MIDORI_ASSERT(window < kWindowMax && gUiState.contexts[window], "UiWindowFrame: no context for window {}", window);
    const auto state = WindowGetState(window);
    if (!state) {
        return;
    }
    ImGui::SetCurrentContext(gUiState.contexts[window]);
    ImGuiIO& io = ImGui::GetIO();

    const std::int64_t now = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::int64_t last = std::exchange(gUiState.frameTimes[window], now);
    io.DeltaTime = kFirstFrameSeconds;
    if (last != 0 && now > last) {
        using Ticks = std::chrono::steady_clock::duration;
        io.DeltaTime = std::chrono::duration<float>(Ticks(now - last)).count();
    }
    io.DisplaySize = ImVec2(static_cast<float>(state->width), static_cast<float>(state->height));

    ImGui::NewFrame();
    // ImGui::ShowDemoWindow();
    const CanvasView focused = AppWindowView(window);
    const bool hasCanvas = viewport && focused != kCanvasViewInvalid;
    StateOverlay(*state, hasCanvas ? &gAppState.canvasViews[focused] : nullptr,
                 hasCanvas ? &gAppState.canvases[gAppState.canvasViews[focused].canvas] : nullptr, tools);
    for (const CanvasViewState& shown : gAppState.canvasViews) {
        if (shown.id == kCanvasViewInvalid || shown.window != window || shown.rect.width <= 0
            || shown.rect.height <= 0) {
            continue;
        }
        ImDrawList* background = ImGui::GetBackgroundDrawList();
        background->PushClipRect(ImVec2(static_cast<float>(shown.rect.x), static_cast<float>(shown.rect.y)),
                                 ImVec2(static_cast<float>(shown.rect.x + shown.rect.width),
                                        static_cast<float>(shown.rect.y + shown.rect.height)),
                                 true);
        TagsOverlay(&shown, *state, tools);
        RulersOverlay(&shown, *state, tools);
        LassoOverlay(&shown, *state);
        SelectionSizeOverlay(&shown, *state);
        MoveGridOverlay(&shown, *state);
        ExportZonesOverlay(&shown, *state, tools, gUiState.hidden[window]);
        if (gUiState.tileCellsShown[window] && !gUiState.hidden[window]) {
            TileCellsOverlay(&shown, *state);
        }
        background->PopClipRect();
    }
    TransformOverlay(window, *state);
    WhichKeyOverlay(*state);
    if (gUiState.searchShown[window]) {
        SearchWindow(window);
    }
    gUiState.preferences.hidden = gUiState.hidden[window];
    // Hidden, the panes divide the whole client area; else the middle the docked panels leave.
    if (gUiState.hidden[window]) {
        gAppState.layouts[window].area = {};
        AppLayoutUpdate(window);
        PanesDraw(window, *state);
        BrushAdjustOverlay(window, *state, tools);
        ImGui::Render();
        return;
    }
    if (gUiState.menuBarShown[window] && ImGui::BeginMainMenuBar()) {
        if (ImGui::BeginMenu(TextLabel(Text::File))) {
            MenuAction(window, Text::New, ActionId::CanvasNew);
            MenuAction(window, Text::Open, ActionId::CanvasOpen);
            ImGui::Separator();
            MenuAction(window, Text::Save, ActionId::CanvasSave);
            MenuAction(window, Text::SaveAs, ActionId::CanvasSaveAs);
            MenuAction(window, Text::Export, ActionId::CanvasExport);
            MenuAction(window, Text::ExportZoneExportSelected, ActionId::ExportZoneExportSelected);
            // The file name, its folder on the right.
            const std::vector<std::filesystem::path>& recent = gAppState.recentFiles;
            if (ImGui::BeginMenu(TextLabel(Text::OpenRecent), !recent.empty())) {
                for (std::size_t i = 0; i < recent.size(); ++i) {
                    ImGui::PushID(static_cast<int>(i));
                    if (ImGui::MenuItem(PathUtf8(recent[i].filename()).c_str(),
                                        PathUtf8(recent[i].parent_path()).c_str())) {
                        ActionRequestPush(window, ActionId::CanvasOpenRecent, static_cast<std::uint32_t>(i));
                    }
                    ImGui::PopID();
                }
                ImGui::Separator();
                MenuAction(window, Text::RecentClear, ActionId::CanvasRecentClear);
                ImGui::EndMenu();
            }
            ImGui::Separator();
            MenuAction(window, Text::Exit, ActionId::AppQuit);
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu(TextLabel(Text::Edit))) {
            MenuAction(window, Text::Undo, ActionId::HistoryUndo);
            MenuAction(window, Text::Redo, ActionId::HistoryRedo);
            ImGui::Separator();
            MenuAction(window, Text::Cut, ActionId::EditCut);
            MenuAction(window, Text::Copy, ActionId::EditCopy);
            MenuAction(window, Text::Paste, ActionId::EditPaste);
            ImGui::Separator();
            MenuAction(window, Text::ColorAdjust, ActionId::SelectionColorAdjust);
            MenuAction(window, Text::ColorAdjustLevels, ActionId::SelectionLevels);
            ImGui::Separator();
            MenuAction(window, Text::SettingsMenu, ActionId::PanelSettings, gUiState.settingsShown[window]);
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu(TextLabel(Text::WindowMenu))) {
            MenuAction(window, Text::Fullscreen, ActionId::WindowFullscreen,
                       state->displayMode == WindowDisplayMode::Fullscreened);
            MenuAction(window, Text::HideUi, ActionId::UiToggle, gUiState.hidden[window]);
            ImGui::Separator();
            MenuAction(window, Text::WindowNewMenu, ActionId::WindowNew);
            MenuAction(window, Text::TabDuplicate, ActionId::ViewDuplicate);
            MenuAction(window, Text::SplitRight, ActionId::ViewSplitRight);
            MenuAction(window, Text::SplitDown, ActionId::ViewSplitDown);
            MenuAction(window, Text::TabClose, ActionId::ViewClose);
            ImGui::Separator();
            MenuAction(window, Text::View, ActionId::PanelView, gUiState.viewShown[window]);
            MenuAction(window, Text::Toolbar, ActionId::PanelToolbar, gUiState.toolbarShown[window]);
            MenuAction(window, Text::Tools, ActionId::PanelTools, gUiState.toolsShown[window]);
            MenuAction(window, Text::Tool, ActionId::PanelTool, gUiState.toolShown[window]);
            MenuAction(window, Text::Layers, ActionId::PanelLayers, gUiState.layersShown[window]);
            MenuAction(window, Text::Tags, ActionId::PanelTags, gUiState.tagsShown[window]);
            MenuAction(window, Text::ExportZones, ActionId::PanelExportZones, gUiState.exportZonesShown[window]);
            MenuAction(window, Text::Color, ActionId::PanelColor, gUiState.colorShown[window]);
            MenuAction(window, Text::Help, ActionId::PanelHelp, gUiState.helpShown[window]);
            MenuAction(window, Text::MenuBar, ActionId::PanelMenuBar, gUiState.menuBarShown[window]);
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu(TextLabel(Text::Debug))) {
            MenuAction(window, Text::TileAtlas, ActionId::DebugTileAtlas, gUiState.tileAtlasShown[window]);
            MenuAction(window, Text::TileCells, ActionId::DebugTileCells, gUiState.tileCellsShown[window]);
            MenuAction(window, Text::Statistics, ActionId::DebugStatistics, gUiState.statisticsShown[window]);
            MenuAction(window, Text::ImGuiMetrics, ActionId::DebugImGuiMetrics, gUiState.imguiMetricsShown[window]);
            ImGui::Separator();
            MenuAction(window, Text::Benchmark, ActionId::DebugBenchmark);
            ImGui::EndMenu();
        }
        ImGui::EndMainMenuBar();
    }
    // Panels dock around the canvas, which shows and takes input through the empty middle.
    const ImGuiID dockSpace = ImGui::DockSpaceOverViewport(0, nullptr, ImGuiDockNodeFlags_PassthruCentralNode);
    if (const ImGuiDockNode* middle = ImGui::DockBuilderGetCentralNode(dockSpace)) {
        gAppState.layouts[window].area = CanvasViewRect{
            .x = static_cast<int>(std::lround(middle->Pos.x)),
            .y = static_cast<int>(std::lround(middle->Pos.y)),
            .width = static_cast<int>(std::lround(middle->Size.x)),
            .height = static_cast<int>(std::lround(middle->Size.y)),
        };
    }
    AppLayoutUpdate(window);
    PanesDraw(window, *state);
    if (viewport && gUiState.viewShown[window]) {
        if (ImGui::Begin(TextLabel(Text::View), &gUiState.viewShown[window])) {
            ImGui::Text(TextGet(Text::ViewZoom), std::abs(viewport->zoomX) * 100.0f,
                        viewport->rot * 180.0f / std::numbers::pi_v<float>);
            // The pointer in canvas units, as painting places it.
            const CanvasViewRect& rect = gAppState.canvasViews[focused].rect;
            const float centerX = static_cast<float>(rect.x) + std::floor(static_cast<float>(rect.width) * 0.5f);
            const float centerY = static_cast<float>(rect.y) + std::floor(static_cast<float>(rect.height) * 0.5f);
            const Viewport under = ViewportMove(*viewport, -(gAppState.pointerX - centerX) / state->dpiScale,
                                                -(gAppState.pointerY - centerY) / state->dpiScale);
            ImGui::Text(TextGet(Text::ViewCenter), viewport->posX, viewport->posY);
            ImGui::Text(TextGet(Text::ViewPointer), under.posX, under.posY);
            if (ImGui::Button(ShortcutLabel(Text::FlipX, ActionId::ViewFlipHorizontal).data())) {
                *viewport = ViewportZoom(*viewport, -1.0f, 1.0f, kViewportZoomMin, kViewportZoomMax);
            }
            ImGui::SameLine();
            if (ImGui::Button(ShortcutLabel(Text::FlipY, ActionId::ViewFlipVertical).data())) {
                *viewport = ViewportZoom(*viewport, 1.0f, -1.0f, kViewportZoomMin, kViewportZoomMax);
            }
            ImGui::SameLine();
            if (ImGui::Button(ShortcutLabel(Text::Reset, ActionId::ViewReset).data())) {
                const float zoom = AppZoomDefault(state->dpiScale);
                *viewport = ViewportSnap(ViewportResetZoomRotation(*viewport, zoom), state->dpiScale);
            }
            ImGui::ColorEdit4(TextLabel(Text::Background), &backgroundColor->r);
        }
        ImGui::End();
    }
    if (gUiState.toolbarShown[window]) {
        ToolbarWindow(window, tools);
    }
    if (gUiState.toolsShown[window]) {
        ToolsWindow(window, tools);
    }
    if (gUiState.toolShown[window]) {
        ToolWindow(window, tools);
    }
    if (gUiState.tileAtlasShown[window]) {
        TileAtlasWindow(window);
    }
    BenchmarkWindow(window);
    if (gUiState.statisticsShown[window]) {
        StatisticsWindow(window);
    }
    if (gUiState.imguiMetricsShown[window]) {
        ImGui::ShowMetricsWindow(&gUiState.imguiMetricsShown[window]);
    }
    if (gUiState.layersShown[window]) {
        LayersWindow(window);
    }
    if (gUiState.tagsShown[window]) {
        TagsWindow(window);
    }
    if (gUiState.exportZonesShown[window]) {
        ExportZonesWindow(window);
    }
    if (gUiState.colorShown[window]) {
        ColorWindow(window, tools);
    }
    if (gUiState.settingsShown[window]) {
        SettingsWindow(window);
    }
    if (gUiState.helpShown[window]) {
        HelpWindow(window, tools);
    }
    ColorAdjustWindow(window);
    LevelsWindow(window);
    BrushAdjustOverlay(window, *state, tools);
    ImGui::Render();
    UiPreferences& preferences = gUiState.preferences;
    preferences.viewShown = gUiState.viewShown[window];
    preferences.toolShown = gUiState.toolShown[window];
    preferences.toolbarShown = gUiState.toolbarShown[window];
    preferences.toolsShown = gUiState.toolsShown[window];
    preferences.layersShown = gUiState.layersShown[window];
    preferences.tagsShown = gUiState.tagsShown[window];
    preferences.exportZonesShown = gUiState.exportZonesShown[window];
    preferences.colorShown = gUiState.colorShown[window];
    preferences.helpShown = gUiState.helpShown[window];
    preferences.menuBarShown = gUiState.menuBarShown[window];
    // With no ini file, ImGui only flags that its windows moved or resized.
    if (io.WantSaveIniSettings) {
        preferences.imguiSettings = ImGui::SaveIniSettingsToMemory();
        io.WantSaveIniSettings = false;
    }
}

} // namespace Midori
