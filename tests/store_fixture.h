// SPDX-License-Identifier: GPL-3.0-or-later
// A fake ipatool, a store service on 127.0.0.1 and a synthetic .ipa. Nothing leaves this machine.
#pragma once
#include "storeaccount.h"
#include <QDir>
#include <QProcess>
#include <QTcpServer>
#include <QTcpSocket>
#include <QtTest>
#include <fcntl.h>
#include <sys/stat.h>

inline bool put(const QString &path, const QByteArray &data) {
    QDir().mkpath(QFileInfo(path).path());
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
}
inline QByteArray page(const QByteArray &apps, int total) {
    return "echo '{\"apps\":[" + apps + "],\"totalCount\":" + QByteArray::number(total) + "}'";
}

struct StoreFixture {
    QTemporaryDir dir;
    const QString tool = dir.filePath("tool"), prefix = dir.filePath("prefix"), runtime = dir.filePath("runtime");
    QTcpServer server;
    QByteArray price = "0", size = "\"1000\"", kind = "software", name = "<b>Name</b>"; // what a lookup or search says
    int requests = 0;
    StoreFixture() {
        QDir().mkpath(prefix);
        QDir().mkpath(runtime + "/System/Library");
        // Records its arguments, then runs the script of its first one.
        put(tool, "#!/bin/sh\necho \"$*\" >> \"$0.calls\"\npage=$5 folder=$9\n. \"$0.$1\"\n");
        QFile(tool).setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        on("auth", "echo '{\"email\":\"someone@example.invalid\",\"success\":true}'");
        on("list-purchases", page("", 0));
        on("purchase", "echo '{\"success\":true}'");
        on("download", "cp \"$0.ipa\" \"$folder/a.ipa\"; echo \"{\\\"output\\\":\\\"$folder/a.ipa\\\",\\\"success\\\":true}\"");
        const QString tree = dir.filePath("zip");
        put(tree + "/Payload/A.app/Info.plist", "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleName</key>"
                                                "<string>Name</string><key>CFBundleExecutable</key><string>A</string></dict></plist>");
        put(tree + "/Payload/A.app/A", "not a Mach-O file");
        QProcess zip;
        zip.setWorkingDirectory(tree);
        zip.start("/usr/bin/python3", {"-I", "-m", "zipfile", "-c", tool + ".ipa", "Payload"});
        zip.waitForFinished();
        server.listen(QHostAddress::LocalHost);
        QObject::connect(&server, &QTcpServer::newConnection, &server, [this] {
            QTcpSocket *socket = server.nextPendingConnection();
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket] {
                socket->readAll();
                ++requests;
                const QByteArray body = "{\"results\":[{\"kind\":\"" + kind + "\",\"trackId\":1,\"bundleId\":\"a.b\",\"trackName\":\"" + name + "\","
                                        "\"version\":\"1.0\",\"currency\":\"USD\",\"price\":" + price + ",\"fileSizeBytes\":" + size + "}]}";
                socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
        });
    }
    void on(const QString &call, const QByteArray &script) { put(tool + '.' + call, script + '\n'); }
    QByteArray calls() const {
        QFile file(tool + ".calls");
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    }
    QStringList downloads() const { return QDir(dir.path()).entryList({".store-download-*"}, QDir::Dirs | QDir::Hidden); }
    static StoreSearch::App app() {
        StoreSearch::App a;
        a.id = 1; a.bundleId = "a.b"; a.name = "Name"; a.price = 0; a.size = 1000;
        return a;
    }
    StoreOptions options() const {
        StoreOptions o;
        o.dataRoot = dir.filePath("data");
        o.prefix = prefix;
        o.runtimeTree = runtime;
        o.runner.tool = tool;
        o.runner.pollMs = 50;
        o.store.baseUrl = QUrl(QString("http://127.0.0.1:%1").arg(server.serverPort()));
        o.keyring = [](QObject *, std::function<void(const QString &)> done) { done({}); };
        o.terminal = "/bin/true";
        o.diskCheck = [](const QString &, qint64) { return QString(); };
        return o;
    }
};
