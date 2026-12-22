// SPDX-License-Identifier: GPL-3.0-or-later
#include "nightlybucket.h"
#include "nightlydownload.h"
#include "safefs.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>

static const QString kId = "nightly-20261221-a187a99405", kStem = "darling-20261221-a187a99405-";
static const QString kSums = kStem + "SHA256SUMS", kMacho = kStem + "macho.tar.xz", kHost = kStem + "host-x86_64.tar.xz";

static QByteArray content(int size, char seed) {
    QByteArray data(size, seed); for (int i = 0; i < size; ++i) data[i] = char(seed + i % 251);
    return data;
}
static QByteArray slurp(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}
static void spit(const QString &path, const QByteArray &data) {
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(data);
}

struct Fixture {
    QTemporaryDir tmp;
    FakeBucket bucket;
    QString dir = tmp.filePath("downloads");
    const QByteArray macho = content(300000, 'm'), host = content(5000, 'h');
    Nightly build;
    NightlyDownloader::Options options;
    QStringList notes;
    Fixture() {
        bucket.files[kMacho] = macho;
        bucket.files[kHost] = host;
        bucket.files[kSums] = sumsFor(macho, host);
        build.id = kId;
        build.macho = asset(kMacho, macho);
        build.host = asset(kHost, host);
        build.sums = asset(kSums, bucket.files[kSums]);
        options.baseUrl = bucket.url();
        options.preflight = [](const QString &, qint64) { return QString(); };
        options.stallMs = 2000;
        options.retries = 2;
        options.backoffMs = 1;
    }
    static QByteArray sumsFor(const QByteArray &macho, const QByteArray &host) {
        auto sha = [](const QByteArray &d) { return QCryptographicHash::hash(d, QCryptographicHash::Sha256).toHex(); };
        return sha(macho) + "  " + kMacho.toLatin1() + "\n" + sha(host) + "  " + kHost.toLatin1() + "\n";
    }
    NightlyAsset asset(const QString &name, const QByteArray &data) const {
        QUrl url = bucket.url();
        url.setPath(url.path() + "/nightly/20261221/" + name);
        return {name, url, data.size(), QCryptographicHash::hash(data, QCryptographicHash::Md5).toBase64()};
    }
    NightlyDownloader::Result run() {
        NightlyDownloader downloader(options);
        QObject::connect(&downloader, &NightlyDownloader::note, [this](const QString &text) { notes << text; });
        return downloader.run(build, dir);
    }
    QString path(const QString &name) const { return dir + "/" + name; }
    QByteArray part() const { return slurp(path(kMacho + ".part")); }
    // The state a run leaves after `bytes` of the macho archive arrived.
    void partial(int bytes, const QByteArray &etag = "v1", qint64 size = -1) {
        QDir().mkdir(dir);
        QFile::setPermissions(dir, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        spit(path(kMacho + ".part"), macho.left(bytes));
        spit(path(kMacho + ".part.json"),
             QJsonDocument(QJsonObject{{"url", build.macho.url.toString()}, {"size", size < 0 ? build.macho.size : size},
                                       {"md5", QString::fromLatin1(build.macho.md5)}, {"etag", QString::fromLatin1(etag)}}).toJson());
    }
    QByteArray machoRanges() const {
        QByteArray all;
        for (const auto &r : bucket.requests) if (r.name == kMacho) all += (r.range.isEmpty() ? QByteArray("-") : r.range) + ";";
        return all;
    }
};

#define VERIFY_COMPLETE(f, run) do { \
    const NightlyDownloader::Result got = (run); \
    QVERIFY2(got.status == NightlyDownloader::Status::Complete, qPrintable(got.error)); \
    QCOMPARE(slurp(got.macho), (f).macho); \
    QCOMPARE(slurp(got.host), (f).host); \
    QVERIFY(!QFileInfo::exists((f).path(kMacho + ".part")) && !QFileInfo::exists((f).path(kMacho + ".part.json"))); \
} while (false)
#define VERIFY_FAILED(run, text) do { \
    const NightlyDownloader::Result got = (run); \
    QCOMPARE(got.status, NightlyDownloader::Status::Failed); \
    QVERIFY2(got.error.contains(text), qPrintable(got.error)); \
    QVERIFY(got.macho.isEmpty()); \
} while (false)

class NightlyDownloadTest : public QObject {
    Q_OBJECT
private slots:
    void downloadsIntoAPrivateDirectoryAndKeepsVerifiedFiles() {
        Fixture f;
        NightlyDownloader downloader(f.options);
        QList<qint64> done;
        qint64 total = 0;
        connect(&downloader, &NightlyDownloader::progress, [&](qint64 d, qint64 t) { done << d; total = t; });
        const auto result = downloader.run(f.build, f.dir);
        VERIFY_COMPLETE(f, result);
        QCOMPARE(slurp(result.sums), f.bucket.files[kSums]);
        QCOMPARE(total, f.build.macho.size + f.build.host.size + f.build.sums.size);
        QCOMPARE(done.last(), total);
        QVERIFY(std::is_sorted(done.begin(), done.end()));
        const auto others = QFile::ReadGroup | QFile::WriteGroup | QFile::ExeGroup | QFile::ReadOther | QFile::WriteOther | QFile::ExeOther;
        QVERIFY(!(QFileInfo(f.dir).permissions() & others));
        QVERIFY(!(QFileInfo(result.macho).permissions() & others));
        const int requests = f.bucket.requests.size();
        VERIFY_COMPLETE(f, f.run());
        QCOMPARE(f.bucket.requests.size(), requests);
    }

    void resumesAfterADroppedConnection() {
        Fixture f;
        f.bucket.queued[kMacho] = {{head("200 OK", f.macho.size(), tag("v1")) + f.macho.left(100000)}};
        VERIFY_COMPLETE(f, f.run());
        QCOMPARE(f.machoRanges(), QByteArray("-;bytes=100000-;"));
        QCOMPARE(f.bucket.requests[2].ifRange, QByteArray("v1"));
    }

    void startsOverWhenTheServerIgnoresTheRange() {
        Fixture f;
        f.partial(1000);
        f.bucket.queued[kMacho] = {{head("200 OK", f.macho.size(), tag("v1")) + f.macho}};
        VERIFY_COMPLETE(f, f.run());
        QCOMPARE(f.machoRanges(), QByteArray("bytes=1000-;"));
        QVERIFY(f.notes.join(' ').contains("did not resume"));
    }

    void startsOverOnAWrongRangeOrETag_data() {
        QTest::addColumn<QByteArray>("headers");
        QTest::addColumn<QString>("why");
        QTest::newRow("range") << QByteArray(tag("v1") + "Content-Range: bytes 0-299999/300000\r\n") << "another range";
        QTest::newRow("total") << QByteArray(tag("v1") + "Content-Range: bytes 1000-299999/300001\r\n") << "another range";
        QTest::newRow("etag") << QByteArray(tag("v2") + "Content-Range: bytes 1000-299999/300000\r\n") << "has changed";
        QTest::newRow("no etag") << QByteArray("Content-Range: bytes 1000-299999/300000\r\n") << "has changed";
    }
    void startsOverOnAWrongRangeOrETag() {
        QFETCH(QByteArray, headers);
        QFETCH(QString, why);
        Fixture f;
        f.partial(1000);
        // Bytes that would corrupt the file if they were appended.
        f.bucket.queued[kMacho] = {{head("206 Partial Content", 299000, headers) + QByteArray(299000, 'x')}};
        VERIFY_COMPLETE(f, f.run());
        QCOMPARE(f.machoRanges(), QByteArray("bytes=1000-;-;"));
        QVERIFY2(f.notes.join(' ').contains(why), qPrintable(f.notes.join(' ')));
    }

    void startsOverWithoutARequestedRangeWhenTheSavedStateDoesNotMatch() {
        Fixture f;
        f.partial(1000, "v1", 299999);
        VERIFY_COMPLETE(f, f.run());
        QCOMPARE(f.machoRanges(), QByteArray("-;"));
    }

    void refusesMoreThanTheListedSize() {
        Fixture f;
        f.bucket.queued[kMacho] = {{head("200 OK", -1, tag("v1")) + f.macho + "extra"}};
        VERIFY_FAILED(f.run(), "more than the listed size");
        QVERIFY(!QFileInfo::exists(f.path(kMacho + ".part")));
        QVERIFY(!QFileInfo::exists(f.path(kMacho)));
    }

    void keepsAShortFileAndRefusesAnotherSize() {
        Fixture f;
        f.options.retries = 0;
        f.bucket.queued[kMacho] = {{head("200 OK", -1, tag("v1")) + f.macho.left(1234)}};
        VERIFY_FAILED(f.run(), "ended early");
        QCOMPARE(f.part(), f.macho.left(1234));
        f.bucket.queued[kMacho] = {{head("200 OK", 10, tag("v2")) + "0123456789"}};
        VERIFY_FAILED(f.run(), "differs in size");
        QCOMPARE(f.part(), f.macho.left(1234));
        VERIFY_COMPLETE(f, f.run());
    }

    void removesAFileWithAWrongChecksum_data() {
        QTest::addColumn<bool>("md5");
        QTest::newRow("md5") << true;
        QTest::newRow("sha256") << false;
    }
    void removesAFileWithAWrongChecksum() {
        QFETCH(bool, md5);
        Fixture f;
        QByteArray other = f.macho;
        other[7] = 'x';
        if (md5) { // the file and SHA256SUMS agree, the listing does not
            f.build.macho.md5 = f.asset(kMacho, other).md5;
        } else {
            f.bucket.files[kSums] = Fixture::sumsFor(other, f.host);
            f.build.sums = f.asset(kSums, f.bucket.files[kSums]);
        }
        VERIFY_FAILED(f.run(), md5 ? "MD5" : "SHA-256");
        QVERIFY(!QFileInfo::exists(f.path(kMacho + ".part")));
        QVERIFY(!QFileInfo::exists(f.path(kMacho + ".part.json")));
        QVERIFY(!QFileInfo::exists(f.path(kMacho)));
    }

    void refusesRedirects() {
        Fixture f;
        FakeBucket elsewhere;
        f.bucket.queued[kSums] = {{head("302 Found", 0, "Location: " + elsewhere.url().toEncoded() + "/x\r\n")}};
        VERIFY_FAILED(f.run(), "redirect");
        QTest::qWait(50);
        QVERIFY(elsewhere.requests.isEmpty());
        QCOMPARE(f.bucket.requests.size(), 1);
    }

    void refusesOtherAddressesAndPlainHttp() {
        Fixture f;
        f.build.host.url.setHost("localhost");
        VERIFY_FAILED(f.run(), "address");
        f.options.baseUrl = QUrl("http://example.invalid/o");
        VERIFY_FAILED(f.run(), "HTTPS");
        QVERIFY(f.bucket.requests.isEmpty());
    }

    void retriesABoundedNumberOfTimes() {
        Fixture f;
        const FakeBucket::Reply busy{head("503 Service Unavailable", 0)};
        f.bucket.queued[kSums] = {busy, busy};
        VERIFY_COMPLETE(f, f.run());
        Fixture g;
        g.bucket.queued[kSums] = {busy, busy, busy};
        VERIFY_FAILED(g.run(), "HTTP 503");
        QCOMPARE(g.bucket.count(kSums), 3);
    }

    void givesUpOnAStalledTransferAndKeepsThePart() {
        Fixture f;
        f.options.stallMs = 200;
        f.options.retries = 1;
        f.bucket.queued[kMacho] = {{head("200 OK", f.macho.size(), tag("v1")) + f.macho.left(5000), true},
                                   {head("206 Partial Content", f.macho.size() - 5000,
                                         tag("v1") + "Content-Range: bytes 5000-299999/300000\r\n"), true}};
        VERIFY_FAILED(f.run(), "no data arrived");
        QCOMPARE(f.machoRanges(), QByteArray("-;bytes=5000-;"));
        QCOMPARE(f.part(), f.macho.left(5000));
    }

    void cancelKeepsThePartAndTheNextRunResumes() {
        Fixture f;
        f.bucket.queued[kMacho] = {{head("200 OK", f.macho.size(), tag("v1")) + f.macho.left(100000), true}};
        NightlyDownloader downloader(f.options);
        connect(&downloader, &NightlyDownloader::progress, [&](qint64 done, qint64) {
            if (done >= f.build.sums.size + 100000) downloader.cancel();
        });
        const auto result = downloader.run(f.build, f.dir);
        QCOMPARE(result.status, NightlyDownloader::Status::Cancelled);
        QVERIFY(result.error.contains("resume"));
        QCOMPARE(f.part(), f.macho.left(100000));
        VERIFY_COMPLETE(f, f.run());
        QCOMPARE(f.machoRanges(), QByteArray("-;bytes=100000-;"));
    }

    void allowsOneDownloaderPerBuild() {
        Fixture f;
        QString error;
        QVERIFY(SafeFs::ensureDirectory(f.tmp.path(), "downloads", 0700, &error));
        const SafeFs::Fd held(SafeFs::lockFile(f.tmp.path(), "downloads/" + kId + ".lock", 0700, &error));
        QVERIFY(held.fd >= 0);
        VERIFY_FAILED(f.run(), "already being downloaded");
        QVERIFY(f.bucket.requests.isEmpty());
    }

    void checksTheDiskFloorBeforeAnyRequest() {
        Fixture f;
        f.partial(1000);
        qint64 needed = 0;
        f.options.preflight = [&](const QString &, qint64 bytes) { needed = bytes; return QString("floor."); };
        VERIFY_FAILED(f.run(), "floor.");
        QCOMPARE(needed, f.build.macho.size - 1000 + f.build.host.size + f.build.sums.size);
        QVERIFY(f.bucket.requests.isEmpty());
    }

    void stopsWhenTheDiskFloorIsReachedMidTransfer() {
        Fixture f;
        f.options.floorEveryBytes = 1000; // SHA256SUMS is shorter
        int calls = 0;
        f.options.preflight = [&](const QString &, qint64) { return ++calls > 1 ? QString("floor.") : QString(); };
        VERIFY_FAILED(f.run(), "floor. Free some space");
        QVERIFY(!f.part().isEmpty());
    }

    void refusesAnArchiveOverTheSizeLimit() {
        Fixture f;
        f.build.macho.size = Nightlies::kMaxArchiveBytes + 1;
        VERIFY_FAILED(f.run(), "size or address");
        QVERIFY(f.bucket.requests.isEmpty());
    }

    void resumesByLastModifiedWithoutAnETag() {
        Fixture f;
        const QByteArray date = "Mon, 21 Dec 2026 00:00:00 GMT", modified = "Last-Modified: " + date + "\r\n";
        f.bucket.queued[kMacho] = {{head("200 OK", f.macho.size(), modified) + f.macho.left(100000)},
                                   {head("206 Partial Content", f.macho.size() - 100000, modified + "Content-Range: bytes 100000-299999/300000\r\n")
                                    + f.macho.mid(100000)}};
        VERIFY_COMPLETE(f, f.run());
        QCOMPARE(f.machoRanges(), QByteArray("-;bytes=100000-;"));
        QCOMPARE(f.bucket.requests[2].ifRange, date);
    }

    void asksForTheDiskFloorAgainFromTheStartAfterARestart() {
        Fixture f;
        f.partial(250000);
        f.options.floorEveryBytes = 100000; // counted from 250000 it would never be asked
        int calls = 0;
        f.options.preflight = [&](const QString &, qint64) { return ++calls > 1 ? QString("floor.") : QString(); };
        f.bucket.queued[kMacho] = {{head("200 OK", f.macho.size(), tag("v1")) + f.macho}};
        VERIFY_FAILED(f.run(), "floor.");
    }

    void dropsATransferThatTrickles() {
        Fixture f;
        f.options.rateWindowMs = 300; // needs 1228 bytes, far sooner than the stall timeout
        f.options.retries = 0;
        f.bucket.queued[kMacho] = {{head("200 OK", f.macho.size(), tag("v1")) + f.macho.left(100), true}};
        VERIFY_FAILED(f.run(), "too slow");
        QCOMPARE(f.part(), f.macho.left(100));
    }

    void neverResumesWithoutAStrongValidator_data() {
        QTest::addColumn<QByteArray>("headers");
        QTest::newRow("none") << QByteArray();
        QTest::newRow("weak etag") << tag("W/\"v1\"");
    }
    void neverResumesWithoutAStrongValidator() {
        QFETCH(QByteArray, headers);
        Fixture f;
        f.bucket.queued[kMacho] = {{head("200 OK", f.macho.size(), headers) + f.macho.left(100000)}};
        VERIFY_COMPLETE(f, f.run());
        QCOMPARE(f.machoRanges(), QByteArray("-;-;"));
    }

    void startsOverWhenTheServerHasNoSuchRange() {
        Fixture f;
        f.partial(1000);
        f.bucket.queued[kMacho] = {{head("416 Range Not Satisfiable", 0)}};
        VERIFY_COMPLETE(f, f.run());
        QCOMPARE(f.machoRanges(), QByteArray("bytes=1000-;-;"));
        QVERIFY(f.notes.join(' ').contains("no such range"));
    }

    void namesTheFolderAndSizeWhenCancelled() {
        Fixture f;
        f.partial(1000);
        NightlyDownloader downloader(f.options);
        downloader.cancel();
        const auto result = downloader.run(f.build, f.dir);
        QVERIFY2(result.error.contains(f.dir) && result.error.contains(QString::number(QFileInfo(f.path(kMacho + ".part")).size()
            + QFileInfo(f.path(kMacho + ".part.json")).size() + QFileInfo(f.path(kId + ".lock")).size())), qPrintable(result.error));
    }

    void removesOnlyOldUnlockedLeftoversOfOtherBuilds() {
        Fixture f;
        f.partial(1000);
        const auto name = [](int day) { return QString("darling-202611%1-0000000000-macho.tar.xz.part").arg(day); };
        const auto age = [&](const QString &file, int days) {
            QFile old(f.path(file));
            QVERIFY(old.open(QIODevice::ReadWrite));
            QVERIFY(old.setFileTime(QDateTime::currentDateTimeUtc().addDays(-days), QFileDevice::FileModificationTime));
        };
        for (int day : {10, 11, 12}) spit(f.path(name(day)), "12345");
        spit(f.tmp.filePath("victim"), "keep");
        QVERIFY(QFile::link(f.tmp.filePath("victim"), f.path("darling-20261113-0000000000-macho.tar.xz")));
        spit(f.path("notes.txt"), "keep");
        age(name(10), 8);
        age(name(11), 6);
        age(name(12), 8);
        age("notes.txt", 8);
        age(kMacho + ".part", 8); // this build's own part is resumed, however old
        QString error;
        const SafeFs::Fd held(SafeFs::lockFile(f.tmp.path(), "downloads/nightly-20261112-0000000000.lock", 0700, &error));
        QVERIFY(held.fd >= 0);
        VERIFY_COMPLETE(f, f.run());
        QVERIFY(!QFileInfo::exists(f.path(name(10))));
        QVERIFY(QFileInfo::exists(f.path(name(11))) && QFileInfo::exists(f.path(name(12))) && QFileInfo::exists(f.path("notes.txt")));
        QVERIFY(QFileInfo(f.path("darling-20261113-0000000000-macho.tar.xz")).isSymLink());
        QCOMPARE(slurp(f.tmp.filePath("victim")), QByteArray("keep"));
        QVERIFY2(f.notes.join(' ').contains("20261110-0000000000 from " + f.dir + ": 5 bytes freed"), qPrintable(f.notes.join(' ')));
        QCOMPARE(f.machoRanges(), QByteArray("bytes=1000-;"));
    }

    void refusesSymlinksAndOpenDirectories() {
        Fixture f;
        QVERIFY(QDir().mkdir(f.tmp.filePath("real")));
        QVERIFY(QFile::link(f.tmp.filePath("real"), f.dir));
        VERIFY_FAILED(f.run(), "0700");
        QVERIFY(QDir(f.tmp.filePath("real")).isEmpty());
        QVERIFY(QFile::remove(f.dir));

        f.partial(0);
        QVERIFY(QFile::remove(f.path(kMacho + ".part")));
        spit(f.tmp.filePath("victim"), "keep");
        QVERIFY(QFile::link(f.tmp.filePath("victim"), f.path(kMacho + ".part")));
        VERIFY_FAILED(f.run(), "Remove");
        QCOMPARE(slurp(f.tmp.filePath("victim")), QByteArray("keep"));

        QVERIFY(QFile::setPermissions(f.dir, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner | QFile::ReadOther));
        VERIFY_FAILED(f.run(), "0700");
    }
};

QTEST_GUILESS_MAIN(NightlyDownloadTest)
#include "nightlydownload_test.moc"
