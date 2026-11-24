#include "wayland_input.hpp"

#include "security_policy.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <fcntl.h>
#include <poll.h>
#include <linux/input-event-codes.h>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>

#include <QDebug>
#include <QSocketNotifier>

#include <wayland-client-protocol.h>
#include <virtual-keyboard-unstable-v1-client-protocol.h>
#include <wlr-virtual-pointer-unstable-v1-client-protocol.h>
#include <xdg-output-unstable-v1-client-protocol.h>
#include <xkbcommon/xkbcommon.h>

namespace {

constexpr std::uint32_t kPointerButtonReleased = 0;
constexpr std::uint32_t kPointerButtonPressed = 1;
constexpr std::uint32_t kKeyboardKeyReleased = 0;
constexpr std::uint32_t kKeyboardKeyPressed = 1;
constexpr std::uint32_t kKeyboardKeymapFormatXkbV1 = 1;
constexpr std::uint32_t kPointerAxisVertical = 0;
constexpr std::uint32_t kPointerAxisHorizontal = 1;
constexpr std::uint32_t kPointerAxisSourceWheel = 0;
constexpr std::uint32_t kPointerAxisSourceFinger = WL_POINTER_AXIS_SOURCE_FINGER;
constexpr double kDiscreteStep = 15.0;

} // namespace

namespace hkcf {

namespace {

const wl_registry_listener kRegistryListener = {
    .global = WaylandInput::handleGlobal,
    .global_remove = WaylandInput::handleGlobalRemove,
};

const wl_output_listener kOutputListener = {
    .geometry = WaylandInput::outputGeometry,
    .mode = WaylandInput::outputMode,
    .done = WaylandInput::outputDone,
    .scale = WaylandInput::outputScale,
    .name = WaylandInput::outputName,
    .description = WaylandInput::outputDescription,
};

std::optional<int> createMemfd(const char* name) {
#ifdef MFD_CLOEXEC
    {
        const int fd = memfd_create(name, MFD_CLOEXEC);
        if (fd >= 0)
            return fd;
    }
#endif

    char path[] = "/tmp/hypr-kdeconnect-keymap.XXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0)
        return std::nullopt;
    const int flags = fcntl(fd, F_GETFD);
    if (flags >= 0)
        fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    unlink(path);
    return fd;
}

bool writeAll(int fd, const char* data, std::size_t size) {
    std::size_t offset = 0;
    while (offset < size) {
        const ssize_t written = write(fd, data + offset, size - offset);
        if (written < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (written == 0)
            return false;
        offset += static_cast<std::size_t>(written);
    }
    return true;
}

} // namespace

WaylandInput::WaylandInput() {
    m_timer.start();
}

WaylandInput::~WaylandInput() {
    cleanup();
}

bool WaylandInput::ensureReady() {
    if (m_display) {
        pollfd socket{wl_display_get_fd(m_display), POLLIN, 0};
        if (poll(&socket, 1, 0) > 0) {
            if (socket.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                setError(QStringLiteral("Wayland display disconnected"));
                cleanup();
                return false;
            }
            if (socket.revents & POLLIN)
                readEvents();
        }
        // If an existing connection failed during this operation, report that
        // failure before retrying with a fresh device on the next operation.
        if (!m_display || dispatchFailed())
            return false;
    }
    if (m_pointer && m_keyboard)
        return true;
    if (!m_display && !connect())
        return false;
    if (!createDevices()) {
        cleanup();
        return false;
    }
    notifyLayoutChanged();
    return true;
}

QString WaylandInput::lastError() const {
    return m_lastError;
}

bool WaylandInput::connect() {
    m_display = wl_display_connect(nullptr);
    if (!m_display) {
        setError(QStringLiteral("failed to connect to Wayland display"));
        return false;
    }

    m_registry = wl_display_get_registry(m_display);
    if (!m_registry) {
        setError(QStringLiteral("failed to get Wayland registry"));
        cleanup();
        return false;
    }

    wl_registry_add_listener(m_registry, &kRegistryListener, this);
    if (wl_display_roundtrip(m_display) < 0 || wl_display_roundtrip(m_display) < 0 ||
        (m_outputManager && wl_display_roundtrip(m_display) < 0)) {
        setError(QStringLiteral("failed to read Wayland registry"));
        cleanup();
        return false;
    }

    if (!m_seat) {
        setError(QStringLiteral("Wayland compositor did not expose wl_seat"));
        cleanup();
        return false;
    }

    if (!m_virtualPointerManager) {
        setError(QStringLiteral("Wayland compositor did not expose zwlr_virtual_pointer_manager_v1"));
        cleanup();
        return false;
    }

    if (!m_virtualKeyboardManager) {
        setError(QStringLiteral("Wayland compositor did not expose zwp_virtual_keyboard_manager_v1"));
        cleanup();
        return false;
    }

    if (dispatchFailed())
        return false;

    const int fd = wl_display_get_fd(m_display);
    m_readNotifier = new QSocketNotifier(fd, QSocketNotifier::Read, &m_notifierOwner);
    QObject::connect(m_readNotifier, &QSocketNotifier::activated, m_readNotifier, [this] { readEvents(); });
    m_writeNotifier = new QSocketNotifier(fd, QSocketNotifier::Write, &m_notifierOwner);
    m_writeNotifier->setEnabled(false);
    QObject::connect(m_writeNotifier, &QSocketNotifier::activated, m_writeNotifier, [this] { flush(); });
    return true;
}

bool WaylandInput::createDevices() {
    m_pointer = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(m_virtualPointerManager, m_seat);
    m_keyboard = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(m_virtualKeyboardManager, m_seat);
    if (!m_pointer || !m_keyboard) {
        setError(QStringLiteral("failed to create Wayland input devices"));
        return false;
    }
    if (!sendKeyboardKeymap())
        return false;

    zwlr_virtual_pointer_v1_axis_source(m_pointer, kPointerAxisSourceWheel);
    if (!m_display || wl_display_roundtrip(m_display) < 0) {
        setError(QStringLiteral("failed to sync Wayland input devices"));
        return false;
    }
    return !dispatchFailed();
}

bool WaylandInput::sendKeyboardKeymap() {
    const auto keymapText = m_keyResolver.keymapText();
    if (keymapText.empty()) {
        setError(QStringLiteral("failed to serialize xkb keymap"));
        return false;
    }
    auto* state = m_keyResolver.createState(m_xkbState);
    if (!state)
        return false;
    const std::size_t size = keymapText.size() + 1;
    const auto fd = createMemfd("hypr-kdeconnect-keymap");
    if (!fd) {
        xkb_state_unref(state);
        setError(QStringLiteral("failed to create keymap fd"));
        return false;
    }

    bool ok = true;
    if (ftruncate(*fd, static_cast<off_t>(size)) != 0)
        ok = false;
    else
        ok = writeAll(*fd, keymapText.c_str(), size);

    if (!ok) {
        const QString error = QStringLiteral("failed to write keymap fd: %1").arg(QString::fromLocal8Bit(std::strerror(errno)));
        close(*fd);
        xkb_state_unref(state);
        setError(error);
        return false;
    }

    zwp_virtual_keyboard_v1_keymap(m_keyboard, kKeyboardKeymapFormatXkbV1, *fd, static_cast<std::uint32_t>(size));
    const auto depressed = xkb_state_serialize_mods(state, XKB_STATE_MODS_DEPRESSED);
    const auto latched = xkb_state_serialize_mods(state, XKB_STATE_MODS_LATCHED);
    const auto locked = xkb_state_serialize_mods(state, XKB_STATE_MODS_LOCKED);
    const auto group = xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_EFFECTIVE);
    zwp_virtual_keyboard_v1_modifiers(m_keyboard, depressed, latched, locked, group);
    // The requests are queued (libwayland duplicated the fd), so the compositor
    // will receive this keymap even if flush() reports backpressure now. Adopt
    // it unconditionally: rolling back here would desynchronize the slot map.
    close(*fd);
    if (m_xkbState)
        xkb_state_unref(m_xkbState);
    m_xkbState = state;
    m_lastDepressed = depressed;
    m_lastLatched = latched;
    m_lastLocked = locked;
    m_lastGroup = group;
    flush();
    return m_display != nullptr;
}

bool WaylandInput::pointerMotion(double dx, double dy) {
    const auto safeDx = security::boundedFinite(dx, security::kMaxPointerDelta);
    const auto safeDy = security::boundedFinite(dy, security::kMaxPointerDelta);
    if (!safeDx || !safeDy) {
        setError(QStringLiteral("invalid pointer motion delta"));
        return false;
    }
    if (!ensureReady())
        return false;
    zwlr_virtual_pointer_v1_motion(m_pointer, timeMs(), wl_fixed_from_double(*safeDx), wl_fixed_from_double(*safeDy));
    zwlr_virtual_pointer_v1_frame(m_pointer);
    return flush();
}

bool WaylandInput::pointerMotionAbsolute(double x, double y, std::optional<QSize> advertisedExtent) {
    const auto safeX = security::boundedFinite(x, security::kMaxAbsoluteCoordinate);
    const auto safeY = security::boundedFinite(y, security::kMaxAbsoluteCoordinate);
    if (!safeX || !safeY) {
        setError(QStringLiteral("invalid absolute pointer coordinates"));
        return false;
    }
    if (!ensureReady())
        return false;

    auto bounds = outputBounds();
    if (advertisedExtent) {
        if (bounds.size() != *advertisedExtent)
            return false; // The client is still using the pre-resize EIS device.
        bounds.moveTopLeft({0, 0});
    }
    const auto clampedX = static_cast<int>(std::clamp(*safeX - bounds.x(), 0.0, static_cast<double>(bounds.width())));
    const auto clampedY = static_cast<int>(std::clamp(*safeY - bounds.y(), 0.0, static_cast<double>(bounds.height())));

    zwlr_virtual_pointer_v1_motion_absolute(m_pointer,
                                            timeMs(),
                                            static_cast<std::uint32_t>(clampedX),
                                            static_cast<std::uint32_t>(clampedY),
                                            static_cast<std::uint32_t>(bounds.width()),
                                            static_cast<std::uint32_t>(bounds.height()));
    zwlr_virtual_pointer_v1_frame(m_pointer);
    return flush();
}

bool WaylandInput::pointerButton(std::uint32_t button, bool pressed) {
    if (!security::isAllowedPointerButton(button)) {
        setError(QStringLiteral("invalid pointer button"));
        return false;
    }
    if (!ensureReady())
        return false;
    zwlr_virtual_pointer_v1_button(m_pointer, timeMs(), button, pressed ? kPointerButtonPressed : kPointerButtonReleased);
    zwlr_virtual_pointer_v1_frame(m_pointer);
    return flush();
}

bool WaylandInput::pointerAxis(double dx, double dy, bool stopX, bool stopY) {
    const auto safeDx = security::boundedFinite(dx, security::kMaxAxisDelta);
    const auto safeDy = security::boundedFinite(dy, security::kMaxAxisDelta);
    if (!safeDx || !safeDy) {
        setError(QStringLiteral("invalid pointer axis delta"));
        return false;
    }
    if (!ensureReady())
        return false;

    const auto time = timeMs();
    const auto queueDelta = [&](std::uint32_t axis, double delta, double& remainder) {
        if (delta == 0)
            return false;
        const double total = delta + remainder;
        const auto value = wl_fixed_from_double(total);
        remainder = total - wl_fixed_to_double(value);
        if (!value)
            return false;
        zwlr_virtual_pointer_v1_axis(m_pointer, time, axis, value);
        zwlr_virtual_pointer_v1_axis_source(m_pointer, kPointerAxisSourceFinger);
        return true;
    };
    const bool horizontal = queueDelta(kPointerAxisHorizontal, *safeDx, m_axisRemainderX);
    const bool vertical = queueDelta(kPointerAxisVertical, *safeDy, m_axisRemainderY);
    if (horizontal || vertical)
        zwlr_virtual_pointer_v1_frame(m_pointer);

    if (stopX) {
        m_axisRemainderX = 0;
        zwlr_virtual_pointer_v1_axis_stop(m_pointer, time, kPointerAxisHorizontal);
        zwlr_virtual_pointer_v1_axis_source(m_pointer, kPointerAxisSourceFinger);
    }
    if (stopY) {
        m_axisRemainderY = 0;
        zwlr_virtual_pointer_v1_axis_stop(m_pointer, time, kPointerAxisVertical);
        zwlr_virtual_pointer_v1_axis_source(m_pointer, kPointerAxisSourceFinger);
    }
    if (stopX || stopY)
        zwlr_virtual_pointer_v1_frame(m_pointer);
    return flush();
}

bool WaylandInput::pointerAxisDiscrete(std::uint32_t axis, int steps) {
    if (!security::isAllowedDiscreteAxis(axis)) {
        setError(QStringLiteral("invalid discrete pointer axis"));
        return false;
    }
    if (!ensureReady())
        return false;

    const int boundedSteps = security::clampDiscreteScrollSteps(steps);
    const auto pointerAxis = axis == 1 ? kPointerAxisHorizontal : kPointerAxisVertical;
    if (boundedSteps == 0) {
        zwlr_virtual_pointer_v1_axis_stop(m_pointer, timeMs(), pointerAxis);
        zwlr_virtual_pointer_v1_axis_source(m_pointer, kPointerAxisSourceWheel);
        zwlr_virtual_pointer_v1_frame(m_pointer);
        return flush();
    }

    const double value = boundedSteps * kDiscreteStep;
    zwlr_virtual_pointer_v1_axis_discrete(m_pointer, timeMs(), pointerAxis, wl_fixed_from_double(value), boundedSteps);
    zwlr_virtual_pointer_v1_axis_source(m_pointer, kPointerAxisSourceWheel);
    zwlr_virtual_pointer_v1_frame(m_pointer);
    return flush();
}

bool WaylandInput::keyboardKeycode(std::uint32_t keycode, bool pressed, bool repeated) {
    if (!security::isAllowedKeyboardKeycode(keycode)) {
        setError(QStringLiteral("invalid keyboard keycode"));
        return false;
    }
    if (!ensureReady())
        return false;

    const bool wasHeld = m_pressedKeycodes.contains(keycode);
    if (pressed)
        m_pressedKeycodes.insert(keycode);
    else
        m_pressedKeycodes.erase(keycode);
    zwp_virtual_keyboard_v1_key(m_keyboard, timeMs(), keycode, pressed ? kKeyboardKeyPressed : kKeyboardKeyReleased);
    // Queue the matching XKB state before flushing. The key request remains
    // queued on EAGAIN; skipping its state update would permanently lose a
    // modifier press/release before the next pointer request drains the queue.
    // A repeat has no new logical hold; xkbcommon counts modifier presses.
    if (!repeated && wasHeld != pressed)
        updateModifiers(keycode, pressed);
    return flush();
}

void WaylandInput::updateModifiers(std::uint32_t keycode, bool pressed) {
    if (!m_keyboard || !m_xkbState)
        return;

    xkb_state_update_key(m_xkbState, static_cast<xkb_keycode_t>(keycode + 8), pressed ? XKB_KEY_DOWN : XKB_KEY_UP);

    const std::uint32_t depressed = xkb_state_serialize_mods(m_xkbState, XKB_STATE_MODS_DEPRESSED);
    const std::uint32_t latched = xkb_state_serialize_mods(m_xkbState, XKB_STATE_MODS_LATCHED);
    const std::uint32_t locked = xkb_state_serialize_mods(m_xkbState, XKB_STATE_MODS_LOCKED);
    const std::uint32_t group = xkb_state_serialize_layout(m_xkbState, XKB_STATE_LAYOUT_EFFECTIVE);

    if (depressed == m_lastDepressed && latched == m_lastLatched && locked == m_lastLocked && group == m_lastGroup)
        return;

    m_lastDepressed = depressed;
    m_lastLatched = latched;
    m_lastLocked = locked;
    m_lastGroup = group;

    zwp_virtual_keyboard_v1_modifiers(m_keyboard, depressed, latched, locked, group);
}

std::optional<ResolvedKey> WaylandInput::resolveKeysym(std::uint32_t keysym) {
    if (!ensureReady())
        return std::nullopt;
    const auto revision = m_keyResolver.revision();
    auto resolved = m_keyResolver.resolveOrExtend(keysym, m_pressedKeycodes, m_xkbState);
    if (m_keyResolver.revision() != revision && !sendKeyboardKeymap()) {
        m_keyResolver.rollback();
        return std::nullopt;
    }
    return resolved;
}

bool WaylandInput::keyboardKeysym(std::uint32_t keysym, bool pressed) {
    if (!security::isAllowedKeysym(keysym)) {
        setError(QStringLiteral("invalid keyboard keysym"));
        return false;
    }
    if (!pressed && !m_heldKeysyms.contains(keysym))
        return true;
    if (!ensureReady())
        return false;
    auto held = m_heldKeysyms.find(keysym);
    const auto generation = m_generation;
    const bool repeated = held != m_heldKeysyms.end();
    const auto resolved = repeated ? std::optional<ResolvedKey>(*held) : resolveKeysym(keysym);
    if (!resolved)
        return false;
    if (pressed) {
        if (!ensureReady())
            return false;
        if (!repeated) {
            m_heldKeysyms.insert(keysym, *resolved);
            ++m_keysymKeyHolds[resolved->evdevKeycode];
            bool ok = true;
            for (const auto code : resolved->modifierKeycodes) {
                if (m_modifierHolds[code]++ == 0)
                    ok = keyboardKeycode(code, true) && ok;
                if (m_generation != generation)
                    return false;
            }
            return keyboardKeycode(resolved->evdevKeycode, true) && ok;
        }
        return keyboardKeycode(resolved->evdevKeycode, true, repeated);
    }
    bool ok = true;
    if (--m_keysymKeyHolds[resolved->evdevKeycode] == 0) {
        m_keysymKeyHolds.remove(resolved->evdevKeycode);
        ok = keyboardKeycode(resolved->evdevKeycode, false);
        if (m_generation != generation)
            return false;
    }
    for (auto it = resolved->modifierKeycodes.rbegin(); it != resolved->modifierKeycodes.rend(); ++it) {
        if (--m_modifierHolds[*it] == 0) {
            m_modifierHolds.remove(*it);
            ok = keyboardKeycode(*it, false) && ok;
            if (m_generation != generation)
                return false;
        }
    }
    m_heldKeysyms.remove(keysym);
    return ok;
}

QRect WaylandInput::logicalBounds() const {
    return !m_display && m_lastPublishedBounds.isValid() ? m_lastPublishedBounds : outputBounds();
}

std::uint32_t WaylandInput::timeMs() const {
    return static_cast<std::uint32_t>(m_timer.elapsed());
}

QRect WaylandInput::outputBounds() const {
    QRect bounds;
    for (const auto& [name, output] : m_outputs) {
        const auto& geometry = output.current;
        if (!geometry.logicalSize.isEmpty()) {
            bounds |= QRect(geometry.logicalPosition, geometry.logicalSize);
        } else if (!geometry.mode.isEmpty()) {
            auto size = geometry.mode;
            if (geometry.transform % 2 == 1)
                size.transpose();
            bounds |= QRect(geometry.position, size / geometry.scale);
        }
    }
    return bounds.isEmpty() ? QRect(0, 0, 1920, 1080) : bounds;
}

void WaylandInput::notifyLayoutChanged() {
    const auto bounds = outputBounds();
    if (bounds == m_lastPublishedBounds)
        return;
    m_lastPublishedBounds = bounds;
    if (m_layoutChanged)
        m_layoutChanged();
}

bool WaylandInput::dispatchFailed() {
    if (!m_globalsRemoved && !wl_display_get_error(m_display))
        return false;
    setError(m_globalsRemoved ? QStringLiteral("Wayland input global was removed")
                              : QStringLiteral("Wayland display disconnected or returned a protocol error"));
    cleanup();
    return true;
}

void WaylandInput::readEvents() {
    if (!m_display)
        return;
    while (wl_display_prepare_read(m_display) != 0) {
        if (wl_display_dispatch_pending(m_display) < 0 || m_globalsRemoved) {
            dispatchFailed();
            return;
        }
    }
    wl_display_read_events(m_display);
    wl_display_dispatch_pending(m_display);
    if (dispatchFailed())
        return;
    notifyLayoutChanged();
    flush();
}

bool WaylandInput::flush() {
    if (!m_display)
        return false;
    if (wl_display_flush(m_display) >= 0) {
        m_writeNotifier->setEnabled(false);
        return true;
    }
    if (errno == EAGAIN) {
        m_writeNotifier->setEnabled(true);
        return true; // The request is queued and the write notifier will retry.
    }
    setError(QStringLiteral("failed to flush Wayland events: %1").arg(QString::fromLocal8Bit(std::strerror(errno))));
    cleanup();
    return false;
}

void WaylandInput::cleanup() {
    for (auto** slot : {&m_readNotifier, &m_writeNotifier}) {
        if (auto* notifier = std::exchange(*slot, nullptr)) {
            notifier->setEnabled(false);
            notifier->deleteLater();
        }
    }
    if (m_pointer || m_keyboard)
        ++m_generation;
    m_heldKeysyms.clear();
    m_modifierHolds.clear();
    m_keysymKeyHolds.clear();
    m_pressedKeycodes.clear();
    m_axisRemainderX = 0;
    m_axisRemainderY = 0;
    m_globalsRemoved = false;
    if (m_xkbState) {
        xkb_state_unref(m_xkbState);
        m_xkbState = nullptr;
    }
    if (m_keyboard) {
        zwp_virtual_keyboard_v1_destroy(m_keyboard);
        m_keyboard = nullptr;
    }
    if (m_pointer) {
        zwlr_virtual_pointer_v1_destroy(m_pointer);
        m_pointer = nullptr;
    }
    if (m_virtualKeyboardManager) {
        zwp_virtual_keyboard_manager_v1_destroy(m_virtualKeyboardManager);
        m_virtualKeyboardManager = nullptr;
    }
    if (m_virtualPointerManager) {
        zwlr_virtual_pointer_manager_v1_destroy(m_virtualPointerManager);
        m_virtualPointerManager = nullptr;
    }
    for (auto& [name, output] : m_outputs)
        destroyOutput(output);
    m_outputs.clear();
    if (m_outputManager) {
        zxdg_output_manager_v1_destroy(m_outputManager);
        m_outputManager = nullptr;
    }
    if (m_seat) {
        wl_seat_destroy(m_seat);
        m_seat = nullptr;
    }
    if (m_registry) {
        wl_registry_destroy(m_registry);
        m_registry = nullptr;
    }
    if (m_display) {
        wl_display_disconnect(m_display);
        m_display = nullptr;
    }
}

void WaylandInput::setError(const QString& error) {
    m_lastError = error;
    qWarning() << error;
}

void WaylandInput::handleGlobal(void* data, wl_registry* registry, std::uint32_t name, const char* interface, std::uint32_t version) {
    auto* self = static_cast<WaylandInput*>(data);
    const QString iface = QString::fromLatin1(interface);

    if (iface == QStringLiteral("wl_seat") && !self->m_seat) {
        self->m_seatName = name;
        self->m_seat = static_cast<wl_seat*>(wl_registry_bind(registry, name, &wl_seat_interface, std::min<std::uint32_t>(version, 9)));
    } else if (iface == QStringLiteral("zwlr_virtual_pointer_manager_v1") && !self->m_virtualPointerManager) {
        self->m_pointerManagerName = name;
        self->m_virtualPointerManager = static_cast<zwlr_virtual_pointer_manager_v1*>(
            wl_registry_bind(registry, name, &zwlr_virtual_pointer_manager_v1_interface, std::min<std::uint32_t>(version, 2)));
    } else if (iface == QStringLiteral("zwp_virtual_keyboard_manager_v1") && !self->m_virtualKeyboardManager) {
        self->m_keyboardManagerName = name;
        self->m_virtualKeyboardManager = static_cast<zwp_virtual_keyboard_manager_v1*>(
            wl_registry_bind(registry, name, &zwp_virtual_keyboard_manager_v1_interface, 1));
    } else if (iface == QStringLiteral("wl_output")) {
        auto& output = self->m_outputs[name];
        output.proxy = static_cast<wl_output*>(wl_registry_bind(registry, name, &wl_output_interface, std::min<std::uint32_t>(version, 4)));
        if (output.proxy) {
            wl_output_add_listener(output.proxy, &kOutputListener, &output);
            self->bindLogicalOutput(output);
        }
    } else if (iface == QStringLiteral("zxdg_output_manager_v1") && version >= 3 && !self->m_outputManager) {
        self->m_outputManagerName = name;
        self->m_outputManager = static_cast<zxdg_output_manager_v1*>(
            wl_registry_bind(registry, name, &zxdg_output_manager_v1_interface, 3));
        for (auto& [outputName, output] : self->m_outputs)
            self->bindLogicalOutput(output);
    }
}

void WaylandInput::handleGlobalRemove(void* data, wl_registry*, std::uint32_t name) {
    auto* self = static_cast<WaylandInput*>(data);
    if (auto it = self->m_outputs.find(name); it != self->m_outputs.end()) {
        destroyOutput(it->second);
        self->m_outputs.erase(it);
    } else if ((self->m_seat && name == self->m_seatName) ||
               (self->m_virtualPointerManager && name == self->m_pointerManagerName) ||
               (self->m_virtualKeyboardManager && name == self->m_keyboardManagerName)) {
        self->m_globalsRemoved = true;
    } else if (self->m_outputManager && name == self->m_outputManagerName) {
        // Existing xdg-output objects remain valid after manager removal.
        zxdg_output_manager_v1_destroy(self->m_outputManager);
        self->m_outputManager = nullptr;
    }
}

void WaylandInput::bindLogicalOutput(OutputInfo& output) {
    if (!m_outputManager || !output.proxy || wl_output_get_version(output.proxy) < 2 || output.xdgOutput)
        return;
    static const zxdg_output_v1_listener listener = {
        .logical_position = logicalPosition,
        .logical_size = logicalSize,
        .done = [](void*, zxdg_output_v1*) {},
        .name = [](void*, zxdg_output_v1*, const char*) {},
        .description = [](void*, zxdg_output_v1*, const char*) {},
    };
    output.xdgOutput = zxdg_output_manager_v1_get_xdg_output(m_outputManager, output.proxy);
    if (output.xdgOutput)
        zxdg_output_v1_add_listener(output.xdgOutput, &listener, &output);
}

void WaylandInput::destroyOutput(OutputInfo& output) {
    if (output.xdgOutput)
        zxdg_output_v1_destroy(output.xdgOutput);
    if (!output.proxy)
        return;
    if (wl_output_get_version(output.proxy) >= WL_OUTPUT_RELEASE_SINCE_VERSION)
        wl_output_release(output.proxy);
    else
        wl_output_destroy(output.proxy);
}

void WaylandInput::outputGeometry(void* data, wl_output* output, int32_t x, int32_t y, int32_t, int32_t,
                                  int32_t, const char*, const char*, int32_t transform) {
    auto& info = *static_cast<OutputInfo*>(data);
    info.pending.position = {x, y};
    info.pending.transform = transform;
    if (wl_output_get_version(output) < 2)
        info.current = info.pending;
}

void WaylandInput::outputMode(void* data, wl_output* output, std::uint32_t flags, int32_t width, int32_t height, int32_t) {
    if (!(flags & WL_OUTPUT_MODE_CURRENT))
        return;
    auto& info = *static_cast<OutputInfo*>(data);
    info.pending.mode = {width, height};
    if (wl_output_get_version(output) < 2)
        info.current = info.pending;
}

void WaylandInput::outputDone(void* data, wl_output*) {
    auto& info = *static_cast<OutputInfo*>(data);
    info.current = info.pending;
}

void WaylandInput::outputScale(void* data, wl_output*, int32_t factor) {
    static_cast<OutputInfo*>(data)->pending.scale = std::max(1, factor);
}

void WaylandInput::logicalPosition(void* data, zxdg_output_v1*, int32_t x, int32_t y) {
    static_cast<OutputInfo*>(data)->pending.logicalPosition = {x, y};
}

void WaylandInput::logicalSize(void* data, zxdg_output_v1*, int32_t width, int32_t height) {
    static_cast<OutputInfo*>(data)->pending.logicalSize = {width, height};
}

void WaylandInput::outputName(void*, wl_output*, const char*) {
}

void WaylandInput::outputDescription(void*, wl_output*, const char*) {
}

} // namespace hkcf
