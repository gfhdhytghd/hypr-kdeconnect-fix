#include "eis_input_bridge.hpp"

#include "wayland_input.hpp"
#include "input_state.hpp"
#include "security_policy.hpp"
#include "lookup_keymap.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>

#include <QDebug>
#include <QRect>
#include <QSocketNotifier>

#include <libeis.h>
#include <xkbcommon/xkbcommon.h>

namespace hkcf {

namespace {

struct KeymapFd {
    int fd = -1;
    std::size_t size = 0;
};

std::optional<int> createMemfd(const char* name) {
#ifdef MFD_CLOEXEC
    {
        const int fd = memfd_create(name, MFD_CLOEXEC);
        if (fd >= 0)
            return fd;
    }
#endif

    char path[] = "/tmp/hypr-kdeconnect-eis-keymap.XXXXXX";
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

std::optional<KeymapFd> createKeymapFd(QString* errorText, const LookupKeymap* lookup) {
    char* keymapText = nullptr;
    if (lookup) {
        keymapText = strdup(lookup->text.c_str());
    } else {
        xkb_context* context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        if (!context) {
            if (errorText)
                *errorText = QStringLiteral("failed to create xkb context");
            return std::nullopt;
        }
        xkb_keymap* keymap = xkb_keymap_new_from_names(context, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS);
        if (keymap) {
            keymapText = xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
            xkb_keymap_unref(keymap);
        }
        xkb_context_unref(context);
    }
    if (!keymapText) {
        if (errorText)
            *errorText = QStringLiteral("failed to serialize xkb keymap");
        return std::nullopt;
    }

    const std::size_t size = std::strlen(keymapText) + 1;
    const auto fd = createMemfd("hypr-kdeconnect-eis-keymap");
    if (!fd) {
        free(keymapText);
        if (errorText)
            *errorText = QStringLiteral("failed to create keymap fd");
        return std::nullopt;
    }

    bool ok = true;
    if (ftruncate(*fd, static_cast<off_t>(size)) != 0)
        ok = false;
    else
        ok = writeAll(*fd, keymapText, size);
    free(keymapText);

    if (!ok) {
        const QString text = QStringLiteral("failed to write keymap fd: %1").arg(QString::fromLocal8Bit(std::strerror(errno)));
        close(*fd);
        if (errorText)
            *errorText = text;
        return std::nullopt;
    }

    return KeymapFd{*fd, size};
}

void configureRegion(eis_device* device, const QRect& bounds) {
    eis_region* region = eis_device_new_region(device);
    if (!region)
        return;
    // EIS offsets are unsigned. Advertise coordinates relative to the layout origin.
    eis_region_set_offset(region, 0, 0);
    eis_region_set_size(region,
                        static_cast<std::uint32_t>(std::max(1, bounds.width())),
                        static_cast<std::uint32_t>(std::max(1, bounds.height())));
    eis_region_set_physical_scale(region, 1.0);
    eis_region_add(region);
    eis_region_unref(region);
}

constexpr auto kPointerCapabilities = {EIS_DEVICE_CAP_POINTER, EIS_DEVICE_CAP_POINTER_ABSOLUTE,
                                       EIS_DEVICE_CAP_BUTTON, EIS_DEVICE_CAP_SCROLL};
constexpr auto kSeatCapabilities = {EIS_DEVICE_CAP_KEYBOARD, EIS_DEVICE_CAP_TEXT, EIS_DEVICE_CAP_POINTER,
                                    EIS_DEVICE_CAP_POINTER_ABSOLUTE, EIS_DEVICE_CAP_BUTTON, EIS_DEVICE_CAP_SCROLL};
constexpr unsigned kScrollAndButton = EIS_DEVICE_CAP_SCROLL | EIS_DEVICE_CAP_BUTTON;

} // namespace

EisInputBridge::EisInputBridge(WaylandInput& input, InputState& inputs, QObject* parent, Clock clock)
    : QObject(parent)
    , m_input(input)
    , m_inputs(inputs)
    , m_clock(std::move(clock)) {
    m_rateTimer.start();
    m_input.setLayoutChanged([this] {
        // The Wayland callback can run inside an EIS or D-Bus handler.
        QMetaObject::invokeMethod(this, [this] { refreshAbsoluteDevices(); }, Qt::QueuedConnection);
    });
    // Generate once at startup, independently of any display connection.
    if (auto* context = xkb_context_new(XKB_CONTEXT_NO_FLAGS)) {
        if (auto* base = xkb_keymap_new_from_names(context, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS)) {
            m_lookupKeymap = makeLookupKeymap(base);
            xkb_keymap_unref(base);
        }
        xkb_context_unref(context);
    }
    if (m_lookupKeymap) {
        const auto& map = *m_lookupKeymap;
        qInfo().noquote() << QStringLiteral("EIS lookup keymap: %1 extra symbols, %2 bytes; first omitted code point: %3")
            .arg(map.symbols.size()).arg(map.text.size() + 1)
            .arg(map.firstOmittedKeysym
                     ? (map.firstOmittedCodepoint
                            ? QStringLiteral("U+%1").arg(map.firstOmittedCodepoint, 4, 16, QLatin1Char('0'))
                            : QStringLiteral("none (non-text keysym 0x%1)").arg(*map.firstOmittedKeysym, 0, 16))
                     : QStringLiteral("none"));
    } else {
        qWarning() << "failed to create bounded EIS lookup keymap";
    }
}

EisInputBridge::~EisInputBridge() {
    m_input.setLayoutChanged({});
    cleanup();
}

qint64 EisInputBridge::nowMs() const {
    return m_clock ? m_clock() : m_rateTimer.elapsed();
}

std::optional<int> EisInputBridge::addClient(const QString& sessionId, std::uint32_t deviceTypes, QString* errorText, bool lookupKeyboard) {
    if (const auto it = m_clients.constFind(sessionId); it != m_clients.cend())
        dispatch(it->context);
    if (const auto it = m_clients.constFind(sessionId); it != m_clients.cend()) {
        if (it->connected) {
            if (errorText)
                *errorText = QStringLiteral("EIS client already exists for session");
            return std::nullopt;
        }
        // libeis does not emit a disconnect event for a fd closed before
        // handshake. An explicit retry may replace that pending fd.
        removeClient(sessionId);
    }

    // libeis does not identify a backend fd until its handshake completes.
    // One context per session also makes an unhandshaken fd revocable.
    eis* context = eis_new(this);
    if (!context) {
        if (errorText)
            *errorText = QStringLiteral("failed to create EIS context");
        return std::nullopt;
    }
    eis_log_set_handler(context, nullptr);
    eis_log_set_priority(context, EIS_LOG_PRIORITY_ERROR);

    const int rc = eis_setup_backend_fd(context);
    const int fd = rc < 0 ? rc : eis_backend_fd_add_client(context);
    if (fd < 0) {
        if (errorText)
            *errorText = QStringLiteral("failed to create EIS client fd: %1").arg(QString::fromLocal8Bit(std::strerror(-fd)));
        eis_unref(context);
        return std::nullopt;
    }

    auto* notifier = new QSocketNotifier(eis_get_fd(context), QSocketNotifier::Read, this);
    connect(notifier, &QSocketNotifier::activated, this, [this, context]() {
        dispatch(context);
    });
    m_clients.insert(sessionId, {context, deviceTypes, notifier, lookupKeyboard});
    return fd;
}

void EisInputBridge::removeClient(const QString& sessionId) {
    const auto it = m_clients.find(sessionId);
    if (it == m_clients.end())
        return;
    const auto client = *it;
    m_clients.erase(it);
    client.notifier->setEnabled(false);
    client.notifier->deleteLater();

    const auto seats = m_seats.keys();
    for (auto* seat : seats) {
        auto* owner = m_seats.value(seat)->client;
        if (eis_client_get_context(owner) == client.context) {
            eis_client_disconnect(owner);
            removeSeat(seat);
        }
    }
    // Drops queued events and closes pending handshakes as well as live clients.
    eis_unref(client.context);
}

void EisInputBridge::dispatch(eis* context) {
    eis_dispatch(context);
    while (eis_event* event = eis_get_event(context)) {
        if (eis_event_get_type(event) == EIS_EVENT_CLIENT_DISCONNECT) {
            // Each fd has its own context. Drop it after releasing the current event.
            eis_event_unref(event);
            for (auto it = m_clients.cbegin(); it != m_clients.cend(); ++it) {
                if (it->context == context) {
                    const auto id = it.key();
                    removeClient(id);
                    break;
                }
            }
            return;
        }
        handleEvent(event);
        eis_event_unref(event);
    }
}

void EisInputBridge::handleEvent(eis_event* event) {
    switch (eis_event_get_type(event)) {
    case EIS_EVENT_CLIENT_CONNECT:
        handleClientConnect(eis_event_get_client(event));
        break;
    case EIS_EVENT_CLIENT_DISCONNECT:
        break;
    case EIS_EVENT_SEAT_BIND:
    case EIS_EVENT_SEAT_DEVICE_REQUESTED:
        handleSeatBind(event);
        break;
    case EIS_EVENT_DEVICE_CLOSED:
        handleDeviceClosed(eis_event_get_device(event));
        break;
    case EIS_EVENT_POINTER_MOTION:
    case EIS_EVENT_POINTER_MOTION_ABSOLUTE:
    case EIS_EVENT_BUTTON_BUTTON:
    case EIS_EVENT_SCROLL_DELTA:
    case EIS_EVENT_SCROLL_DISCRETE:
    case EIS_EVENT_SCROLL_STOP:
    case EIS_EVENT_SCROLL_CANCEL:
    case EIS_EVENT_KEYBOARD_KEY:
    case EIS_EVENT_TEXT_KEYSYM:
    case EIS_EVENT_TEXT_UTF8:
        handleInputEvent(event);
        break;
    case EIS_EVENT_DEVICE_STOP_EMULATING:
        releaseInput(eis_event_get_device(event));
        break;
    case EIS_EVENT_DEVICE_READY:
    case EIS_EVENT_SYNC:
    case EIS_EVENT_FRAME:
    case EIS_EVENT_DEVICE_START_EMULATING:
    case EIS_EVENT_PONG:
    case EIS_EVENT_TOUCH_DOWN:
    case EIS_EVENT_TOUCH_UP:
    case EIS_EVENT_TOUCH_MOTION:
        break;
    }
}

void EisInputBridge::handleClientConnect(eis_client* client) {
    if (!client || !eis_client_is_sender(client)) {
        if (client)
            eis_client_disconnect(client);
        return;
    }

    const auto context = std::find_if(m_clients.begin(), m_clients.end(), [client](const auto& state) {
        return state.context == eis_client_get_context(client);
    });
    if (context == m_clients.end()) {
        eis_client_disconnect(client);
        return;
    }
    eis_client_connect(client);
    context->connected = true;

    eis_seat* seat = eis_client_new_seat(client, "default");
    if (!seat)
        return;
    if (context->deviceTypes & 1u) {
        eis_seat_configure_capability(seat, EIS_DEVICE_CAP_KEYBOARD);
        eis_seat_configure_capability(seat, EIS_DEVICE_CAP_TEXT);
    }
    if (context->deviceTypes & 2u) {
        eis_seat_configure_capability(seat, EIS_DEVICE_CAP_POINTER);
        eis_seat_configure_capability(seat, EIS_DEVICE_CAP_POINTER_ABSOLUTE);
        eis_seat_configure_capability(seat, EIS_DEVICE_CAP_BUTTON);
        eis_seat_configure_capability(seat, EIS_DEVICE_CAP_SCROLL);
    }

    auto* state = new SeatState;
    state->client = eis_client_ref(client);
    state->deviceTypes = context->deviceTypes;
    state->lookupKeyboard = context->lookupKeyboard;
    state->lookupRateWindowStartMs = nowMs();
    m_seats.insert(seat, state);
    eis_seat_add(seat);
}

void EisInputBridge::handleSeatBind(eis_event* event) {
    eis_seat* seat = eis_event_get_seat(event);
    SeatState* state = m_seats.value(seat, nullptr);
    if (!state)
        return;

    unsigned requested = 0;
    for (auto cap : kSeatCapabilities) {
        if (eis_event_seat_has_capability(event, cap))
            requested |= cap;
    }
    if (eis_event_get_type(event) == EIS_EVENT_SEAT_BIND)
        state->boundCapabilities = requested;

    const unsigned allowed = ((state->deviceTypes & 1u) ? (EIS_DEVICE_CAP_KEYBOARD | EIS_DEVICE_CAP_TEXT) : 0u) |
                             ((state->deviceTypes & 2u) ? (EIS_DEVICE_CAP_POINTER | EIS_DEVICE_CAP_POINTER_ABSOLUTE | kScrollAndButton) : 0u);
    const unsigned bound = state->boundCapabilities & allowed;
    requested &= bound;

    const auto syncKeyboard = [&](eis_device*& device, unsigned capability, auto create) {
        if (!(bound & capability))
            removeDevice(device);
        else if (!device && (requested & capability))
            device = (this->*create)(seat);
    };
    syncKeyboard(state->keyboard, EIS_DEVICE_CAP_KEYBOARD, &EisInputBridge::addKeyboard);
    syncKeyboard(state->text, EIS_DEVICE_CAP_TEXT, &EisInputBridge::addText);

    const auto syncPointer = [&](eis_device*& device, unsigned& current, unsigned caps, unsigned trigger) {
        if (device && current != caps)
            removeDevice(device);
        current = caps;
        if (!device && caps && (requested & trigger))
            device = addPointer(seat, caps);
    };
    const unsigned relative = bound & (EIS_DEVICE_CAP_POINTER | kScrollAndButton);
    const unsigned absolute = (bound & EIS_DEVICE_CAP_POINTER_ABSOLUTE)
        ? bound & (EIS_DEVICE_CAP_POINTER_ABSOLUTE | kScrollAndButton) : 0u;
    // Deskflow selects an absolute device that also advertises buttons and scrolling.
    syncPointer(state->pointer, state->pointerCapabilities, relative, relative);
    syncPointer(state->absolutePointer, state->absoluteCapabilities, absolute, EIS_DEVICE_CAP_POINTER_ABSOLUTE);
}

void EisInputBridge::handleDeviceClosed(eis_device* device) {
    auto* state = device ? m_seats.value(eis_device_get_seat(device), nullptr) : nullptr;
    if (!state)
        return;
    for (auto** slot : {&state->keyboard, &state->text, &state->pointer, &state->absolutePointer}) {
        if (*slot == device) {
            removeDevice(*slot);
            return;
        }
    }
}

void EisInputBridge::removeDevice(eis_device*& device) {
    if (!device)
        return;
    auto* removed = std::exchange(device, nullptr);
    releaseInput(removed);
    eis_device_remove(removed);
    eis_device_unref(removed);
}

void EisInputBridge::refreshAbsoluteDevices() {
    const auto bounds = m_input.logicalBounds();
    for (auto it = m_seats.begin(); it != m_seats.end(); ++it) {
        auto& state = *it.value();
        if (state.absolutePointer && state.absoluteSize != bounds.size()) {
            removeDevice(state.absolutePointer);
            state.absolutePointer = addPointer(it.key(), state.absoluteCapabilities);
        }
    }
}

void EisInputBridge::handleInputEvent(eis_event* event) {
    auto* device = eis_event_get_device(event);
    auto* state = device ? m_seats.value(eis_device_get_seat(device), nullptr) : nullptr;
    if (!state || (device != state->keyboard && device != state->text && device != state->pointer && device != state->absolutePointer))
        return;
    const auto type = eis_event_get_type(event);
    const bool textEvent = type == EIS_EVENT_TEXT_KEYSYM || type == EIS_EVENT_TEXT_UTF8;
    const bool keyboardEvent = type == EIS_EVENT_KEYBOARD_KEY || textEvent;
    if (keyboardEvent ? (!(state->deviceTypes & 1u) || device != (textEvent ? state->text : state->keyboard))
                      : (!(state->deviceTypes & 2u) || (device != state->pointer && device != state->absolutePointer)))
        return;
    switch (eis_event_get_type(event)) {
    case EIS_EVENT_POINTER_MOTION:
        m_input.pointerMotion(eis_event_pointer_get_dx(event), eis_event_pointer_get_dy(event));
        break;
    case EIS_EVENT_POINTER_MOTION_ABSOLUTE:
        m_input.pointerMotionAbsolute(eis_event_pointer_get_absolute_x(event), eis_event_pointer_get_absolute_y(event),
                                      state->absoluteSize);
        break;
    case EIS_EVENT_BUTTON_BUTTON:
        m_inputs.pointerButton(device, eis_event_button_get_button(event), eis_event_button_get_is_press(event));
        break;
    case EIS_EVENT_SCROLL_DELTA: {
        const auto dx = eis_event_scroll_get_dx(event);
        const auto dy = eis_event_scroll_get_dy(event);
        auto& scroll = m_scroll[device];
        scroll.continuousX |= dx != 0;
        scroll.continuousY |= dy != 0;
        m_input.pointerAxis(dx, dy);
        break;
    }
    case EIS_EVENT_SCROLL_DISCRETE: {
        auto& scroll = m_scroll[device];
        const auto steps = [](int& pending, int delta) {
            if ((pending < 0 && delta > 0) || (pending > 0 && delta < 0))
                pending = 0;
            const auto total = static_cast<std::int64_t>(pending) + delta;
            pending = static_cast<int>(total % 120);
            return static_cast<int>(total / 120);
        };
        const int x = steps(scroll.xRemainder, eis_event_scroll_get_discrete_dx(event));
        const int y = steps(scroll.yRemainder, eis_event_scroll_get_discrete_dy(event));
        if (x != 0)
            m_input.pointerAxisDiscrete(1, x);
        if (y != 0)
            m_input.pointerAxisDiscrete(0, y);
        break;
    }
    case EIS_EVENT_SCROLL_STOP:
    case EIS_EVENT_SCROLL_CANCEL: {
        auto& scroll = m_scroll[device];
        const bool stopX = eis_event_scroll_get_stop_x(event);
        const bool stopY = eis_event_scroll_get_stop_y(event);
        const bool smoothX = stopX && std::exchange(scroll.continuousX, false);
        const bool smoothY = stopY && std::exchange(scroll.continuousY, false);
        if (smoothX || smoothY)
            m_input.pointerAxis(0, 0, smoothX, smoothY);
        if (stopX) {
            scroll.xRemainder = 0;
            if (!smoothX)
                m_input.pointerAxisDiscrete(1, 0);
        }
        if (stopY) {
            scroll.yRemainder = 0;
            if (!smoothY)
                m_input.pointerAxisDiscrete(0, 0);
        }
        break;
    }
    case EIS_EVENT_TEXT_KEYSYM:
        m_inputs.keyboardKeysym(device, eis_event_text_get_keysym(event), eis_event_text_get_keysym_is_press(event));
        break;
    case EIS_EVENT_TEXT_UTF8: {
        const auto decoded = security::decodeTextUtf8(eis_event_text_get_utf8(event));
        if (!decoded)
            break;
        for (const auto point : decoded->toUcs4()) {
            const auto symbol = xkb_utf32_to_keysym(point);
            if (symbol != XKB_KEY_NoSymbol)
                m_inputs.keyboardText(symbol);
        }
        break;
    }
    case EIS_EVENT_KEYBOARD_KEY: {
        const auto code = eis_event_keyboard_get_key(event);
        const bool pressed = eis_event_keyboard_get_key_is_press(event);
        const auto symbol = state->lookupSymbols.constFind(code);
        if (symbol != state->lookupSymbols.cend()) {
            // Releases bypass the press budget so exhaustion cannot stick keys.
            if (pressed) {
                const auto now = nowMs();
                if (now - state->lookupRateWindowStartMs >= security::kNotifyRateWindowMs) {
                    state->lookupRateWindowStartMs = now;
                    state->lookupPresses = 0;
                }
                if (state->lookupPresses >= security::kMaxNotifyEventsPerWindow)
                    break;
                ++state->lookupPresses;
            }
            m_inputs.keyboardKeysym(device, *symbol, pressed);
        } else if (!state->lookupKeyboard || (m_lookupKeymap && m_lookupKeymap->rawKeycodes.contains(code))) {
            // Character base keys and KDE's reserved special/modifier keys
            // retain the raw path, including unadvertised non-text keys.
            m_inputs.keyboardKeycode(device, code, pressed);
        }
        break;
    }
    default:
        break;
    }
}

eis_device* EisInputBridge::addKeyboard(eis_seat* seat) {
    eis_device* device = eis_seat_new_device(seat);
    if (!device)
        return nullptr;
    eis_device_configure_type(device, EIS_DEVICE_TYPE_VIRTUAL);
    eis_device_configure_name(device, "hypr-kdeconnect keyboard");
    eis_device_configure_capability(device, EIS_DEVICE_CAP_KEYBOARD);

    QString errorText;
    auto* state = m_seats.value(seat);
    if (state->lookupKeyboard && !m_lookupKeymap) {
        eis_device_unref(device);
        return nullptr;
    }
    const auto fd = createKeymapFd(&errorText, state->lookupKeyboard ? &*m_lookupKeymap : nullptr);
    if (!fd) {
        qWarning() << "failed to create EIS keyboard keymap:" << errorText;
        eis_device_unref(device);
        return nullptr;
    }
    eis_keymap* keymap = eis_device_new_keymap(device, EIS_KEYMAP_TYPE_XKB, fd->fd, fd->size);
    close(fd->fd);
    if (!keymap) {
        qWarning() << "failed to attach EIS keyboard keymap";
        eis_device_unref(device);
        return nullptr;
    }
    eis_keymap_add(keymap);
    eis_keymap_unref(keymap);
    state->lookupSymbols = state->lookupKeyboard ? m_lookupKeymap->symbols : QHash<std::uint32_t, std::uint32_t>{};

    eis_device_add(device);
    eis_device_resume(device);
    return device;
}

eis_device* EisInputBridge::addText(eis_seat* seat) {
    eis_device* device = eis_seat_new_device(seat);
    if (!device)
        return nullptr;
    eis_device_configure_type(device, EIS_DEVICE_TYPE_VIRTUAL);
    eis_device_configure_name(device, "hypr-kdeconnect text");
    eis_device_configure_capability(device, EIS_DEVICE_CAP_TEXT);
    eis_device_add(device);
    eis_device_resume(device);
    return device;
}

eis_device* EisInputBridge::addPointer(eis_seat* seat, unsigned capabilities) {
    eis_device* device = eis_seat_new_device(seat);
    if (!device)
        return nullptr;
    const bool absolute = capabilities & EIS_DEVICE_CAP_POINTER_ABSOLUTE;
    eis_device_configure_type(device, EIS_DEVICE_TYPE_VIRTUAL);
    eis_device_configure_name(device, absolute ? "hypr-kdeconnect absolute pointer" : "hypr-kdeconnect pointer");
    for (auto cap : kPointerCapabilities) {
        if (capabilities & cap)
            eis_device_configure_capability(device, cap);
    }
    if (absolute) {
        const auto bounds = m_input.logicalBounds();
        m_seats.value(seat)->absoluteSize = bounds.size();
        configureRegion(device, bounds);
    }
    eis_device_add(device);
    eis_device_resume(device);
    return device;
}

void EisInputBridge::releaseInput(eis_device* device) {
    m_inputs.releaseOwner(device);
    const auto scroll = m_scroll.take(device);
    if (scroll.continuousX || scroll.continuousY)
        m_input.pointerAxis(0, 0, scroll.continuousX, scroll.continuousY);
}

void EisInputBridge::removeSeat(eis_seat* seat) {
    SeatState* state = m_seats.take(seat);
    if (!state)
        return;
    removeDevice(state->keyboard);
    removeDevice(state->text);
    removeDevice(state->pointer);
    removeDevice(state->absolutePointer);
    eis_seat_unref(seat);
    eis_client_unref(state->client);
    delete state;
}

void EisInputBridge::cleanup() {
    const auto sessions = m_clients.keys();
    for (const auto& session : sessions)
        removeClient(session);
}

} // namespace hkcf
