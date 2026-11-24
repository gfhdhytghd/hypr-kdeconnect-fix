#pragma once

#include "key_resolver.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>

#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QRect>
#include <QString>

#include <wayland-client.h>

class QSocketNotifier;
struct zxdg_output_manager_v1;
struct zxdg_output_v1;
struct zwlr_virtual_pointer_manager_v1;
struct zwlr_virtual_pointer_v1;
struct zwp_virtual_keyboard_manager_v1;
struct zwp_virtual_keyboard_v1;

namespace hkcf {

class WaylandInput {
  public:
    WaylandInput();
    ~WaylandInput();

    WaylandInput(const WaylandInput&) = delete;
    WaylandInput& operator=(const WaylandInput&) = delete;

    [[nodiscard]] bool ensureReady();
    [[nodiscard]] QString lastError() const;

    bool pointerMotion(double dx, double dy);
    // EIS uses layout-local coordinates and supplies the advertised extent.
    // Other callers supply compositor-logical coordinates.
    bool pointerMotionAbsolute(double x, double y, std::optional<QSize> advertisedExtent = {});
    bool pointerButton(std::uint32_t button, bool pressed);
    bool pointerAxis(double dx, double dy, bool stopX = false, bool stopY = false);
    bool pointerAxisDiscrete(std::uint32_t axis, int steps);
    bool keyboardKeycode(std::uint32_t keycode, bool pressed, bool repeated = false);
    bool keyboardKeysym(std::uint32_t keysym, bool pressed);
    [[nodiscard]] bool isKeycodePressed(std::uint32_t keycode) const { return m_pressedKeycodes.contains(keycode); }
    [[nodiscard]] QRect logicalBounds() const;
    [[nodiscard]] std::uint64_t generation() const { return m_generation; }
    void setLayoutChanged(std::function<void()> callback) { m_layoutChanged = std::move(callback); }
    [[nodiscard]] std::optional<ResolvedKey> resolveKeysym(std::uint32_t keysym);

    static void handleGlobal(void* data, wl_registry* registry, std::uint32_t name, const char* interface, std::uint32_t version);
    static void handleGlobalRemove(void* data, wl_registry* registry, std::uint32_t name);

    static void outputGeometry(void* data,
                               wl_output* output,
                               int32_t x,
                               int32_t y,
                               int32_t physicalWidth,
                               int32_t physicalHeight,
                               int32_t subpixel,
                               const char* make,
                               const char* model,
                               int32_t transform);
    static void outputMode(void* data, wl_output* output, std::uint32_t flags, int32_t width, int32_t height, int32_t refresh);
    static void outputDone(void* data, wl_output* output);
    static void outputScale(void* data, wl_output* output, int32_t factor);
    static void outputName(void* data, wl_output* output, const char* name);
    static void outputDescription(void* data, wl_output* output, const char* description);

  private:
    struct OutputGeometry {
        QPoint position;
        QSize mode;
        QPoint logicalPosition;
        QSize logicalSize;
        int scale = 1;
        int transform = WL_OUTPUT_TRANSFORM_NORMAL;
    };

    struct OutputInfo {
        wl_output* proxy = nullptr;
        zxdg_output_v1* xdgOutput = nullptr;
        OutputGeometry pending;
        OutputGeometry current;
    };

    static void logicalPosition(void* data, zxdg_output_v1*, int32_t x, int32_t y);
    static void logicalSize(void* data, zxdg_output_v1*, int32_t width, int32_t height);
    void bindLogicalOutput(OutputInfo& output);
    static void destroyOutput(OutputInfo& output);
    void readEvents();
    bool dispatchFailed();
    void notifyLayoutChanged();

    [[nodiscard]] bool connect();
    [[nodiscard]] bool createDevices();
    [[nodiscard]] bool sendKeyboardKeymap();
    void updateModifiers(std::uint32_t keycode, bool pressed);
    [[nodiscard]] std::uint32_t timeMs() const;
    [[nodiscard]] QRect outputBounds() const;
    bool flush();
    void cleanup();
    void setError(const QString& error);

    wl_display* m_display = nullptr;
    wl_registry* m_registry = nullptr;
    wl_seat* m_seat = nullptr;
    zxdg_output_manager_v1* m_outputManager = nullptr;
    std::uint32_t m_outputManagerName = 0;
    std::map<std::uint32_t, OutputInfo> m_outputs;
    QObject m_notifierOwner;
    QSocketNotifier* m_readNotifier = nullptr;
    QSocketNotifier* m_writeNotifier = nullptr;
    std::uint32_t m_seatName = 0;
    std::uint32_t m_pointerManagerName = 0;
    std::uint32_t m_keyboardManagerName = 0;
    bool m_globalsRemoved = false;
    std::uint64_t m_generation = 0;
    QRect m_lastPublishedBounds;
    double m_axisRemainderX = 0;
    double m_axisRemainderY = 0;
    std::function<void()> m_layoutChanged;
    zwlr_virtual_pointer_manager_v1* m_virtualPointerManager = nullptr;
    zwp_virtual_keyboard_manager_v1* m_virtualKeyboardManager = nullptr;
    zwlr_virtual_pointer_v1* m_pointer = nullptr;
    zwp_virtual_keyboard_v1* m_keyboard = nullptr;
    QElapsedTimer m_timer;
    QString m_lastError;
    KeyResolver m_keyResolver;
    QHash<std::uint32_t, ResolvedKey> m_heldKeysyms;
    QHash<std::uint32_t, int> m_modifierHolds;
    QHash<std::uint32_t, int> m_keysymKeyHolds;
    std::set<std::uint32_t> m_pressedKeycodes;
    xkb_state* m_xkbState = nullptr;
    std::uint32_t m_lastDepressed = ~0u;
    std::uint32_t m_lastLatched = ~0u;
    std::uint32_t m_lastLocked = ~0u;
    std::uint32_t m_lastGroup = ~0u;
};

} // namespace hkcf
