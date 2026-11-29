// SPDX-License-Identifier: EUPL-1.2
// Screenshot gallery and thumbnail loading, on the offscreen platform.

#include "gui/screenshotgallery.h"
#include "gui/thumbnails.h"

#include <QDir>
#include <QFile>
#include <QImage>
#include <QListView>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

using namespace tb;

namespace {

bool writePng(const QString &path, QSize size, QColor color = Qt::red)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QImage img(size, QImage::Format_RGB32);
    img.fill(color);
    return img.save(path, "PNG");
}

ImageFile fileOf(const QString &path)
{
    for (const ImageFile &f : imageFilesIn(QFileInfo(path).absolutePath()))
        if (f.path == QFileInfo(path).absoluteFilePath())
            return f;
    return {};
}

} // namespace

class TestGui : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void naturalOrder()
    {
        QTemporaryDir tmp;
        for (const char *n : {"shot10.png", "shot2.png", "Shot1.png", "shot02b.png", "a.png"})
            QVERIFY(writePng(tmp.filePath(QLatin1String(n)), QSize(4, 4)));
        QVERIFY(QFile(tmp.filePath(QStringLiteral("notes.txt"))).open(QIODevice::WriteOnly));
        QDir().mkpath(tmp.filePath(QStringLiteral("sub.png")));  // a directory, not an image
        QStringList names;
        for (const ImageFile &f : imageFilesIn(tmp.path()))
            names << QFileInfo(f.path).fileName();
        QCOMPARE(names, (QStringList{QStringLiteral("a.png"), QStringLiteral("Shot1.png"), QStringLiteral("shot2.png"),
                                     QStringLiteral("shot02b.png"), QStringLiteral("shot10.png")}));
        QVERIFY(imageFilesIn(tmp.filePath(QStringLiteral("missing"))).isEmpty());
    }

    void loaderScalesInBackground()
    {
        QTemporaryDir tmp;
        QVERIFY(writePng(tmp.filePath(QStringLiteral("big.png")), QSize(1600, 1000)));
        QVERIFY(writePng(tmp.filePath(QStringLiteral("small.png")), QSize(32, 20)));
        QFile bad(tmp.filePath(QStringLiteral("bad.png")));
        QVERIFY(bad.open(QIODevice::WriteOnly));
        bad.write("not a png");
        bad.close();

        ThumbnailLoader l(QSize(160, 120), 1.0, false);
        QSignalSpy spy(&l, &ThumbnailLoader::loaded);
        const ImageFile big = fileOf(tmp.filePath(QStringLiteral("big.png")));
        const ImageFile small = fileOf(tmp.filePath(QStringLiteral("small.png")));
        const ImageFile broken = fileOf(tmp.filePath(QStringLiteral("bad.png")));
        QVERIFY(l.get(big).isNull());  // never decoded on the caller's thread
        l.get(small);
        l.get(broken);
        QTRY_COMPARE(spy.size(), 3);
        const QPixmap pb = l.get(big);
        QCOMPARE(pb.size(), QSize(160, 100));
        QCOMPARE(l.originalSize(big.path), QSize(1600, 1000));
        QCOMPARE(l.get(small).size(), QSize(32, 20));  // not enlarged
        QVERIFY(l.get(broken).isNull());
        QVERIFY(l.failed(broken));
        QVERIFY(!l.failed(big));
        QCOMPARE(spy.size(), 3);  // served from the cache, no new loads
    }

    void galleryNavigation()
    {
        QTemporaryDir tmp;
        const QString dir = tmp.filePath(QStringLiteral("Screenshots"));
        for (int i = 1; i <= 3; ++i)
            QVERIFY(writePng(dir + QStringLiteral("/s%1.png").arg(i), QSize(320, 200)));
        ScreenshotGallery g(QStringLiteral("Test"), dir);
        g.show();
        QVERIFY(QTest::qWaitForWindowExposed(&g));
        QCOMPARE(g.count(), 3);
        QVERIFY(!g.inViewer());

        g.showImage(dir + QStringLiteral("/s2.png"));
        QVERIFY(g.inViewer());
        QTRY_VERIFY(g.caption().contains(QStringLiteral("320 × 200")));
        QVERIFY(g.caption().contains(QStringLiteral("2 / 3")));
        QTest::keyClick(&g, Qt::Key_Right);
        QCOMPARE(QFileInfo(g.currentPath()).fileName(), QStringLiteral("s3.png"));
        QTest::keyClick(&g, Qt::Key_Right);  // stays on the last one
        QCOMPARE(QFileInfo(g.currentPath()).fileName(), QStringLiteral("s3.png"));
        QTest::keyClick(&g, Qt::Key_Home);
        QCOMPARE(QFileInfo(g.currentPath()).fileName(), QStringLiteral("s1.png"));
        QTest::keyClick(&g, Qt::Key_Escape);  // back to the grid, still open
        QVERIFY(!g.inViewer());
        QVERIFY(g.isVisible());
        auto *grid = g.findChild<QListView *>();
        QVERIFY(grid);
        QCOMPARE(grid->currentIndex().row(), 0);
        QTest::keyClick(grid, Qt::Key_Right);
        QTest::keyClick(&g, Qt::Key_Return);
        QVERIFY(g.inViewer());
        QCOMPARE(QFileInfo(g.currentPath()).fileName(), QStringLiteral("s2.png"));

        // The folder is followed: a new file appears, a deleted current one moves on.
        QVERIFY(writePng(dir + QStringLiteral("/s4.png"), QSize(320, 200)));
        QTRY_COMPARE(g.count(), 4);
        QVERIFY(QFile::remove(dir + QStringLiteral("/s2.png")));
        QTRY_COMPARE(g.count(), 3);
        QVERIFY(g.inViewer());
        QCOMPARE(QFileInfo(g.currentPath()).fileName(), QStringLiteral("s3.png"));

        // Unknown path: the grid.
        g.showImage(dir + QStringLiteral("/nope.png"));
        QVERIFY(!g.inViewer());
    }

    void galleryWaitsForFolder()
    {
        QTemporaryDir tmp;
        const QString dir = tmp.filePath(QStringLiteral("Screenshots"));
        ScreenshotGallery g(QStringLiteral("Test"), dir);
        g.show();
        QCOMPARE(g.count(), 0);
        QVERIFY(writePng(dir + QStringLiteral("/first.png"), QSize(8, 8)));  // creates Screenshots/
        QTRY_COMPARE(g.count(), 1);
        QVERIFY(writePng(dir + QStringLiteral("/second.png"), QSize(8, 8)));  // now watched directly
        QTRY_COMPARE(g.count(), 2);
    }
};

QTEST_MAIN(TestGui)
#include "test_gui.moc"
