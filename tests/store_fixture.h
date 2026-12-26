// SPDX-License-Identifier: GPL-3.0-or-later
// A fake ipatool, a store service on 127.0.0.1 and a synthetic .ipa. Nothing leaves this machine.
#pragma once
#include "macho_fixture.h"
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

inline QByteArray image(int cryptid, quint32 cpu = 0x0100000c) {
    QByteArray c; put32(c, 0x2c); put32(c, 24); put32(c, 0x4000); put32(c, 0x1000); put32(c, cryptid); put32(c, 0);
    return thinWith(cpu == 0x0100000c ? 0 : 3, {c}, cpu);
}
// A flat component package: a XAR of PackageInfo and a gzipped cpio (odc) of the folder argv[1], installed to
// /Applications.
inline const char *kMakePkg = R"(
import gzip, hashlib, os, struct, sys, zlib
def cpio(name, mode, data):
    name = name.encode() + b'\0'
    head = '070707' + ''.join('%06o' % v for v in (0, 0, mode, 0, 0, 1, 0)) + '%011o%06o%011o' % (0, len(name), len(data))
    return head.encode() + name + data
payload = b''
for folder, folders, files in os.walk(sys.argv[1]):
    folders.sort()
    for entry in folders + sorted(files):
        path = os.path.join(folder, entry)
        name = './' + os.path.relpath(path, sys.argv[1])
        payload += cpio(name, 0o40755, b'') if os.path.isdir(path) else cpio(name, 0o100755, open(path, 'rb').read())
payload += cpio('TRAILER!!!', 0, b'')
info = b'<?xml version="1.0"?><pkg-info format-version="2" install-location="/Applications"/>'
heap, toc = bytes(20), '<checksum style="sha1"><offset>0</offset><size>20</size></checksum>'
for number, (name, data) in enumerate((('PackageInfo', info), ('Payload', gzip.compress(payload, mtime=0))), 1):
    digest = hashlib.sha1(data).hexdigest()
    toc += ('<file id="%d"><name>%s</name><type>file</type><data><offset>%d</offset><length>%d</length><size>%d</size>'
            '<encoding style="application/octet-stream"/><archived-checksum style="sha1">%s</archived-checksum>'
            '<extracted-checksum style="sha1">%s</extracted-checksum></data></file>'
            % (number, name, len(heap), len(data), len(data), digest, digest))
    heap += data
toc = ('<?xml version="1.0" encoding="UTF-8"?><xar><toc>' + toc + '</toc></xar>').encode()
packed = zlib.compress(toc)
heap = hashlib.sha1(packed).digest() + heap[20:]
open(sys.argv[2], 'wb').write(struct.pack('>4sHHQQI', b'xar!', 28, 1, len(packed), len(toc), 1) + packed + heap)
)";

inline bool makePkg(const QString &tree, const QString &package) {
    QProcess python;
    python.start("/usr/bin/python3", {"-I", "-c", kMakePkg, tree, package});
    return python.waitForFinished() && python.exitCode() == 0;
}

struct StoreFixture {
    QTemporaryDir dir;
    const QString tool = dir.filePath("tool"), prefix = dir.filePath("prefix"), runtime = dir.filePath("runtime");
    QTcpServer server;
    QByteArray price = "0", size = "\"1000\"", kind = "software", name = "<b>Name</b>"; // what a lookup or search says
    QByteArray devices; // its supportedDevices; empty: none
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
                                        "\"version\":\"1.0\",\"currency\":\"USD\",\"price\":" + price + ",\"fileSizeBytes\":" + size
                                        + (devices.isEmpty() ? QByteArray() : ",\"supportedDevices\":" + devices) + "}]}";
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
    static StoreSearch::App app(qint64 id = 1) {
        StoreSearch::App a;
        a.id = id; a.bundleId = "a.b"; a.name = "Name"; a.price = 0; a.size = 1000;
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
