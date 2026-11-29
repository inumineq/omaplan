#pragma once

#include <QByteArray>
#include <QDate>
#include <QHostAddress>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QStringList>
#include <functional>

class QTcpServer;
class QTcpSocket;

// `omaplan serve`: a small read-only HTTP server over QTcpServer (no extra
// dependency). It reads plan.json on every request -- never the database --
// and renders the page server-side (render.h) in the language of the
// request's Accept-Language header, plus /plan.json, the plan as an
// iCalendar feed at /plan.ics (ics.h), and /style.css, /app.js and
// /i18n/<language>.json from the resources. GET and HEAD only; one request
// per connection.
class PlanServer : public QObject {
    Q_OBJECT
public:
    struct Options {
        QString snapshotPath;
        QHostAddress address = QHostAddress::LocalHost;
        quint16 port = 8787;
        // Omarchy theme state; empty = ~/.local/state/omarchy/current. Tests
        // point it at an empty directory.
        QString themeDirectory;
        // "Today" for the overview; tests fix it.
        std::function<QDate()> today = [] { return QDate::currentDate(); };
        // The page language when Accept-Language names no supported one
        // (Render::kLanguages); empty = "en".
        QString language;
        // Host names served besides loopback names, IP addresses and this
        // machine's own name (e.g. its tailnet name, --host). Any other Host
        // header gets 421, so a site that rebinds its name to 127.0.0.1
        // cannot read the plan.
        QStringList hosts;
    };

    static constexpr int kMaxRequestBytes = 8 * 1024;
    static constexpr int kTimeoutMs = 10000;
    static constexpr int kMaxConnections = 64;

    explicit PlanServer(const Options &options, QObject *parent = nullptr);
    bool listen(QString *error = nullptr);
    quint16 port() const;

    struct Response {
        int status = 200;
        QByteArray contentType;
        QByteArray body;
        QByteArray allow; // set on 405
    };
    // The routing, without sockets: method, request target and the
    // Accept-Language header as received.
    Response respond(const QByteArray &method, const QByteArray &target, const QByteArray &acceptLanguage = {}) const;
    // The page language for an Accept-Language header: the first supported
    // language by q-value, else Options::language, else "en".
    QString language(const QByteArray &acceptLanguage) const;

private:
    void accept();
    void readRequest(QTcpSocket *socket);
    void send(QTcpSocket *socket, const Response &response, bool head);
    QString htmlStyle(const QJsonObject &plan) const;
    bool hostAllowed(const QByteArray &host) const;

    Options m_options;
    QTcpServer *m_server;
    int m_open = 0;
};
