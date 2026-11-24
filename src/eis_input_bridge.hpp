#pragma once

#include "lookup_keymap.hpp"

#include <optional>
#include <functional>

#include <QObject>
#include <QHash>
#include <QSize>
#include <QElapsedTimer>
#include <QString>

struct eis;
struct eis_client;
struct eis_device;
struct eis_event;
struct eis_seat;
class QSocketNotifier;

namespace hkcf {

class WaylandInput;
class InputState;

class EisInputBridge : public QObject {
    Q_OBJECT

  public:
    using Clock = std::function<qint64()>;
    explicit EisInputBridge(WaylandInput& input, InputState& inputs, QObject* parent = nullptr, Clock clock = {});
    ~EisInputBridge() override;

    EisInputBridge(const EisInputBridge&) = delete;
    EisInputBridge& operator=(const EisInputBridge&) = delete;

    [[nodiscard]] std::optional<int> addClient(const QString& sessionId, std::uint32_t deviceTypes, QString* errorText = nullptr,
                                             bool lookupKeyboard = false);

    void removeClient(const QString& sessionId);

  private:
    struct ClientContext {
        eis* context = nullptr;
        std::uint32_t deviceTypes = 0;
        QSocketNotifier* notifier = nullptr;
        bool lookupKeyboard = false;
        bool connected = false;
    };

    struct SeatState {
        eis_client* client = nullptr;
        std::uint32_t deviceTypes = 0;
        eis_device* keyboard = nullptr;
        eis_device* text = nullptr;
        eis_device* pointer = nullptr;
        eis_device* absolutePointer = nullptr;
        unsigned boundCapabilities = 0;
        unsigned pointerCapabilities = 0;
        unsigned absoluteCapabilities = 0;
        QSize absoluteSize;
        bool lookupKeyboard = false;
        QHash<std::uint32_t, std::uint32_t> lookupSymbols;
        qint64 lookupRateWindowStartMs = 0;
        int lookupPresses = 0;
    };

    void dispatch(eis* context);
    void handleEvent(eis_event* event);
    void handleClientConnect(eis_client* client);
    void handleSeatBind(eis_event* event);
    void handleDeviceClosed(eis_device* device);
    void handleInputEvent(eis_event* event);
    void releaseInput(eis_device* device);
    void removeDevice(eis_device*& device);
    void refreshAbsoluteDevices();
    eis_device* addKeyboard(eis_seat* seat);
    eis_device* addText(eis_seat* seat);
    eis_device* addPointer(eis_seat* seat, unsigned capabilities);
    void removeSeat(eis_seat* seat);
    void cleanup();
    qint64 nowMs() const;

    WaylandInput& m_input;
    InputState& m_inputs;
    QHash<QString, ClientContext> m_clients;
    QHash<eis_seat*, SeatState*> m_seats;
    struct ScrollState {
        int xRemainder = 0;
        int yRemainder = 0;
        bool continuousX = false;
        bool continuousY = false;
    };
    QHash<eis_device*, ScrollState> m_scroll;
    std::optional<LookupKeymap> m_lookupKeymap;
    QElapsedTimer m_rateTimer;
    Clock m_clock;
};

} // namespace hkcf
