// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QCryptographicHash>
#include <QFile>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <functional>
#include <memory>

class QNetworkAccessManager;
class QNetworkReply;
// Fetches one pinned release of ipatool into <data>/tools. No other copy of the tool is used.
namespace IpaToolInstall {
QString arch(); // "amd64" or "arm64"; empty where the release has no build
QByteArray pinnedSha256(const QString &arch); // hex, of the release archive
QString toolPath(const QString &dataRoot);
struct Options {
    // All but dataRoot are for tests. Plain http is accepted for 127.0.0.1 only.
    QString dataRoot;
    QUrl releaseUrl = QUrl("https://github.com/majd/ipatool/releases/download/v2.8.3");
    QString redirectHost = "release-assets.githubusercontent.com";
    QString arch = IpaToolInstall::arch();
    QByteArray sha256;                  // empty: the pinned one
    qint64 maxBytes = qint64(128) << 20;
    qint64 maxUnpackedBytes = qint64(256) << 20;
    int stallMs = 60000; // no data for this long
    std::function<QString(const QString &path, qint64 needed)> diskCheck; // empty: DiskFloor
};

// A start() that returns true ends in one finished() unless cancelled. A failure or a cancel leaves nothing behind.
class Installer : public QObject {
    Q_OBJECT
public:
    explicit Installer(const Options &options, QObject *parent = nullptr);
    ~Installer() override;
    bool start(QString *error);
    void cancel();
signals:
    void finished(const QString &error); // empty: installed
private:
    void get(const QUrl &url);
    void receive();
    void downloaded();
    void unpack();
    void unpacked();
    void finish(QString error); // by value: a receiver may start again, which clears `stopped`
    bool allowed(const QUrl &url, const QString &host) const;

    Options options;
    QNetworkAccessManager *network;
    QPointer<QNetworkReply> reply;
    std::unique_ptr<QProcess> tar;
    std::unique_ptr<QTemporaryDir> staging;
    QFile file;
    QCryptographicHash hash{QCryptographicHash::Sha256};
    QTimer stall;
    QString stopped; // why the transfer or tar was stopped here
    bool redirected = false;
};
}
