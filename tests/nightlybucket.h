// SPDX-License-Identifier: GPL-3.0-or-later
// A local stand-in for the nightly bucket; tests never reach the real one.
#pragma once
#include <QMap>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUrl>
#include <algorithm>

inline QByteArray head(const QByteArray &status, qint64 length, const QByteArray &extra = {}) {
    return "HTTP/1.1 " + status + "\r\nConnection: close\r\n" + (length < 0 ? QByteArray() : "Content-Length: " + QByteArray::number(length) + "\r\n")
           + extra + "\r\n";
}
inline QByteArray tag(const QByteArray &etag) { return "ETag: " + etag + "\r\n"; }

// Serves `files` with ranges; a queued reply for a file name replaces one normal answer. A "hang" reply keeps the
// connection open after its bytes.
class FakeBucket : public QTcpServer {
public:
    struct Reply { QByteArray bytes; bool hang = false; };
    struct Request { QString name; QByteArray range, ifRange; };
    QMap<QString, QByteArray> files;
    QMap<QString, QList<Reply>> queued;
    QList<Request> requests;
    QByteArray etag = "v1";
    FakeBucket() {
        listen(QHostAddress::LocalHost);
        connect(this, &QTcpServer::newConnection, this, [this] {
            QTcpSocket *socket = nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, this, [this, socket] {
                const QByteArray all = socket->property("in").toByteArray() + socket->readAll();
                socket->setProperty("in", all);
                if (!all.contains("\r\n\r\n")) return;
                socket->setProperty("in", QByteArray());
                Request request;
                for (const QByteArray &line : all.split('\n')) {
                    // A request with a query is the listing.
                    if (line.startsWith("GET ")) request.name = line.contains('?') ? QString("list") : QString::fromLatin1(line.split(' ')[1]).section('/', -1);
                    if (line.toLower().startsWith("range:")) request.range = line.mid(6).trimmed();
                    if (line.toLower().startsWith("if-range:")) request.ifRange = line.mid(9).trimmed();
                }
                requests << request;
                Reply reply;
                if (!queued[request.name].isEmpty()) reply = queued[request.name].takeFirst();
                else reply.bytes = normal(request);
                socket->write(reply.bytes);
                if (!reply.hang) socket->disconnectFromHost();
            });
        });
    }
    QByteArray normal(const Request &request) const {
        const QByteArray body = files.value(request.name);
        if (request.range.isEmpty()) return head("200 OK", body.size(), tag(etag)) + body;
        const qint64 from = request.range.mid(6, request.range.size() - 7).toLongLong();
        return head("206 Partial Content", body.size() - from,
                    tag(etag) + "Content-Range: bytes " + QByteArray::number(from) + "-" + QByteArray::number(body.size() - 1) + "/"
                        + QByteArray::number(body.size()) + "\r\n") + body.mid(from);
    }
    QUrl url() const { return QUrl(QString("http://127.0.0.1:%1/o").arg(serverPort())); }
    int count(const QString &name) const {
        return int(std::count_if(requests.begin(), requests.end(), [&](const Request &r) { return r.name == name; }));
    }
};
