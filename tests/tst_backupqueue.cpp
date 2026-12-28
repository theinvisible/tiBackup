// Tests for BackupQueue: one backup at a time per disk, others independent of it.

#include <QTest>

#include "backupqueue.h"

class BackupQueueTest : public QObject
{
    Q_OBJECT

    static QStringList start(BackupQueue &q)
    {
        QStringList names;
        while(const auto e = q.takeNext())
            names << e->name;
        return names;
    }

private slots:
    void oneAtATimePerDisk()
    {
        BackupQueue q;
        QVERIFY(q.add("a", "u1", "sda"));
        QVERIFY(q.add("b", "u2", "sda"));   // other partition of the same disk
        QVERIFY(q.add("c", "u3", "sdb"));
        QVERIFY(q.add("d", "u1", "sda"));   // same partition
        QCOMPARE(start(q), (QStringList{ "a", "c" }));
        QCOMPARE(q.waitingBehind("a"), (QStringList{ "b", "d" }));
        QCOMPARE(q.waitingBehind("c"), QStringList());
        QVERIFY(q.isBusy("u1") && !q.isBusy("u2"));

        q.finished("c");
        QCOMPARE(start(q), QStringList());
        q.finished("a");
        QCOMPARE(start(q), QStringList{ "b" });
        QCOMPARE(q.waitingBehind("b"), QStringList{ "d" });
        q.finished("b");
        QCOMPARE(start(q), QStringList{ "d" });
        QCOMPARE(q.waitingBehind("d"), QStringList());
        q.finished("d");
        QVERIFY(!q.isBusy("u1"));
    }
    void unknownDisk()
    {
        // Same partition, but the disk was unknown when one of them was requested.
        BackupQueue q;
        q.add("a", "u1", "");
        q.add("b", "u1", "sda");
        q.add("c", "u2", "");       // two unknown disks are not the same disk
        QCOMPARE(start(q), (QStringList{ "a", "c" }));
        QCOMPARE(q.waitingBehind("a"), QStringList{ "b" });
    }
    void nobodyOvertakes()
    {
        // c conflicts only with the waiting b, not with the running a.
        BackupQueue q;
        q.add("a", "u1", "");
        q.add("b", "u1", "sda");
        q.add("c", "u2", "sda");
        QCOMPARE(start(q), QStringList{ "a" });
        q.finished("a");
        QCOMPARE(start(q), QStringList{ "b" });
        q.finished("b");
        QCOMPARE(start(q), QStringList{ "c" });
    }
    void noDuplicates()
    {
        BackupQueue q;
        QVERIFY(q.add("a", "u1", "sda"));
        QVERIFY(!q.add("a", "u1", "sda"));   // waiting
        QCOMPARE(start(q), QStringList{ "a" });
        QVERIFY(!q.add("a", "u1", "sda"));   // running
        q.finished("a");
        QVERIFY(q.add("a", "u1", "sda"));
    }
    void cancel()
    {
        BackupQueue q;
        q.add("a", "u1", "sda");
        q.add("b", "u1", "sda");
        q.add("c", "u1", "sda");
        start(q);
        QVERIFY(!q.cancel("a"));   // running
        QVERIFY(!q.cancel("x"));
        QVERIFY(q.isWaiting("b"));
        QVERIFY(q.cancel("b"));
        QVERIFY(!q.isWaiting("b"));
        q.finished("a");
        QCOMPARE(start(q), QStringList{ "c" });
    }
    void remembersWhoHadToWait()
    {
        BackupQueue q;
        q.add("a", "u1", "sda");
        const auto a = q.takeNext();
        q.add("b", "u1", "sda");
        QVERIFY(!q.takeNext());
        q.finished("a");
        const auto b = q.takeNext();
        QVERIFY(a && !a->waited);
        QVERIFY(b && b->waited);
    }
};

QTEST_GUILESS_MAIN(BackupQueueTest)

#include "tst_backupqueue.moc"
