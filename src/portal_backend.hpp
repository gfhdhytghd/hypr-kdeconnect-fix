#pragma once

#include "eis_input_bridge.hpp"
#include "input_state.hpp"
#include "wayland_input.hpp"

#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusServiceWatcher>
#include <QDBusVirtualObject>
#include <QElapsedTimer>
#include <QHash>
#include <QVariantMap>

class QTimer;

namespace hkcf {

class PortalBackend : public QDBusVirtualObject {
    Q_OBJECT

  public:
    explicit PortalBackend(QObject* parent = nullptr);

    bool handleMessage(const QDBusMessage& message, const QDBusConnection& connection) override;
    QString introspect(const QString& path) const override;

  private:
    struct Session {
        QSharedPointer<int> inputOwner = QSharedPointer<int>::create(0);
        QString owner;
        QString appId;
        QString clientOwner;
        std::uint32_t requestedTypes = 0;
        qint64 rateWindowStartMs = 0;
        int eventsInRateWindow = 0;
        bool devicesSelected = false;
        bool started = false;
        bool scrollingX = false;
        bool scrollingY = false;
    };

    struct PendingRequest {
        QDBusMessage message;
        QTimer* timer = nullptr;
    };

    static constexpr std::uint32_t kKeyboard = 1;
    static constexpr std::uint32_t kPointer = 2;
    static constexpr std::uint32_t kSupportedDevices = kKeyboard | kPointer;

    [[nodiscard]] bool isAllowedApp(const QString& appId, const QString& sessionPath, const QDBusConnection& connection) const;
    [[nodiscard]] bool isTrustedPortalCaller(const QDBusMessage& message, const QDBusConnection& connection) const;
    [[nodiscard]] bool isSessionOwner(const QDBusMessage& message, const Session& session) const;
    [[nodiscard]] bool isSessionPath(const QString& path) const;
    [[nodiscard]] bool hasDevice(const Session& session, std::uint32_t device) const;
    [[nodiscard]] QDBusMessage response(const QDBusMessage& message, std::uint32_t code, const QVariantMap& results = {}) const;
    [[nodiscard]] QDBusMessage error(const QDBusMessage& message, const QString& name, const QString& text) const;
    [[nodiscard]] QDBusMessage error(const QDBusMessage& message, QDBusError::ErrorType type, const QString& text) const;

    bool handleRemoteDesktop(const QDBusMessage& message, const QDBusConnection& connection);
    bool queueRequest(const QDBusMessage& message, const QDBusConnection& connection);
    bool handleRequest(const QDBusMessage& message, const QDBusConnection& connection);
    QDBusMessage completeRequest(const QDBusMessage& message, const QDBusConnection& connection);
    QSharedPointer<int> sessionToken(const QString& path) const;
    bool handleSession(const QDBusMessage& message, const QDBusConnection& connection);
    bool handleProperties(const QDBusMessage& message, const QDBusConnection& connection);
    bool handleIntrospectable(const QDBusMessage& message, const QDBusConnection& connection);
    bool handlePeer(const QDBusMessage& message, const QDBusConnection& connection);

    QVariant propertyValue(const QString& interface, const QString& property) const;
    QVariantMap propertiesFor(const QString& interface) const;
    bool sendInputResult(const QDBusMessage& message, const QDBusConnection& connection, bool ok);
    bool checkNotifyRate(const QDBusMessage& message, const QDBusConnection& connection, Session& session);

    void closeSession(const QString& path);
    void watchSessionOwners(const Session& session, const QDBusConnection& connection);

    QDBusServiceWatcher* m_ownerWatcher = nullptr;
    QHash<QString, Session> m_sessions;
    QHash<QString, PendingRequest> m_requests;
    WaylandInput m_input;
    InputState m_inputs;
    EisInputBridge m_eis;
    QElapsedTimer m_rateTimer;
};

} // namespace hkcf
