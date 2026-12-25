// SPDX-License-Identifier: GPL-3.0-or-later
// The release is a tar file made here and served from 127.0.0.1.
#pragma once
#include "ipatoolinstall.h"
#include <QDir>
#include <QFileInfo>
#include <QTcpServer>
#include <QTcpSocket>
#include <QtTest>

using namespace IpaToolInstall;

inline const QString kMember = "bin/ipatool-2.8.3-linux-arm64";
inline QByteArray release(const QString &member = kMember) {
    QTemporaryDir dir;
    for (const QString &name : {member, QString("bin/other"), QString("extra")}) {
        QDir().mkpath(QFileInfo(dir.filePath(name)).path());
        QFile f(dir.filePath(name));
        if (f.open(QIODevice::WriteOnly)) f.write(name == member ? "the tool" : "not wanted");
    }
    QProcess tar;
    tar.setWorkingDirectory(dir.path());
    tar.start("tar", {"-czf", "a.tar.gz", "extra", "bin"});
    tar.waitForFinished();
    QFile archive(dir.filePath("a.tar.gz"));
    return archive.open(QIODevice::ReadOnly) ? archive.readAll() : QByteArray();
}

// /v/<name> redirects to `location`; every other path gets `body`, or half of it when `stall` is set.
struct Server {
    QTcpServer tcp;
    QByteArray body = release(), location;
    QStringList paths;
    bool stall = false;
    Server() {
        tcp.listen(QHostAddress::LocalHost);
        location = base() + "/asset";
        QObject::connect(&tcp, &QTcpServer::newConnection, &tcp, [this] {
            QTcpSocket *socket = tcp.nextPendingConnection();
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket] {
                const QByteArray path = socket->readAll().split(' ').value(1);
                paths << path;
                if (path.startsWith("/v/"))
                    socket->write("HTTP/1.1 302 Found\r\nLocation: " + location + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                else
                    socket->write("HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n"
                                  + body.left(stall ? body.size() / 2 : body.size()));
                if (!stall || path.startsWith("/v/")) socket->disconnectFromHost();
            });
        });
    }
    QByteArray base() const { return "http://127.0.0.1:" + QByteArray::number(tcp.serverPort()); }
    Options options(const QString &data) const {
        Options o;
        o.dataRoot = data;
        o.releaseUrl = QUrl(base() + "/v");
        o.redirectHost = "127.0.0.1";
        o.arch = "arm64";
        o.sha256 = QCryptographicHash::hash(body, QCryptographicHash::Sha256).toHex();
        o.diskCheck = [](const QString &, qint64) { return QString(); };
        return o;
    }
};

// Runs one install to its end; returns the error.
inline QString install(const Options &options) {
    Installer installer(options);
    QSignalSpy spy(&installer, &Installer::finished);
    QString error;
    if (!installer.start(&error)) return error;
    if (spy.isEmpty() && !spy.wait(10000)) return "no end";
    return spy[0][0].toString();
}

inline QStringList below(const QString &data) { return QDir(data).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot); }
