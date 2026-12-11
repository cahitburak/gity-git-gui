// Requests through a whole session — the request on the UI side, the worker
// running git — against real repositories, for what only shows end to end:
// how a name typed into a dialog reaches git's argument list, and what a
// superseded history walk still has on its way to the window.
#include "TempRepo.h"

#include "session/RepoSession.h"

#include <gtest/gtest.h>

#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>

#include <functional>

using gity::session::RefKind;
using gity::session::RepoSession;
using gity::test::TempRepo;

namespace {

/// Opens `repo` in `session` and waits for its history to be walked.
bool openAndWait(RepoSession& session, const TempRepo& repo) {
    bool walked = false;
    QEventLoop loop;
    const auto connection = QObject::connect(&session, &RepoSession::finished, &loop,
                                             [&](quint64, double, double, bool) {
                                                 walked = true;
                                                 loop.quit();
                                             });
    QTimer::singleShot(20000, &loop, &QEventLoop::quit);
    session.open(repo.dir());
    loop.exec();
    QObject::disconnect(connection);
    return walked;
}

struct Outcome {
    bool arrived = false;
    bool ok = false;
    QString message;
};

/// Runs `request` and waits for the history edit it starts to finish.
Outcome runEdit(RepoSession& session, const std::function<void()>& request) {
    Outcome outcome;
    QEventLoop loop;
    const auto connection =
        QObject::connect(&session, &RepoSession::historyEditFinished, &loop,
                         [&](const QString&, bool ok, bool, const QString& message) {
                             outcome = {true, ok, message};
                             loop.quit();
                         });
    QTimer::singleShot(20000, &loop, &QEventLoop::quit);
    request();
    loop.exec();
    QObject::disconnect(connection);
    return outcome;
}

bool refExists(const TempRepo& repo, const QString& ref) {
    return gity::session::GitProcess::run(repo.dir(), {"show-ref", "--verify", "--quiet", ref})
        .ok();
}

} // namespace

TEST(SessionCommands, ABranchNamedLikeAnOptionDeletesNothing) {
    // `git branch -D main` is what a new branch called "-D", started from
    // main, used to run.
    TempRepo repo;
    repo.write("a.txt", "one\n");
    repo.commitAll();
    repo.git({"switch", "-q", "-c", "other"});

    RepoSession session;
    ASSERT_TRUE(openAndWait(session, repo));
    const Outcome outcome = runEdit(session, [&] {
        session.requestCreateBranch(QStringLiteral("-D"), QStringLiteral("main"), RefKind::Local,
                                    false);
    });
    ASSERT_TRUE(outcome.arrived);
    EXPECT_FALSE(outcome.ok);
    EXPECT_TRUE(refExists(repo, QStringLiteral("refs/heads/main"))) << "main was deleted";
}

TEST(SessionCommands, ATagNamedLikeAnOptionDeletesNothing) {
    TempRepo repo;
    repo.write("a.txt", "one\n");
    repo.commitAll();
    repo.git({"tag", "v1"});

    RepoSession session;
    ASSERT_TRUE(openAndWait(session, repo));
    const Outcome outcome = runEdit(session, [&] {
        session.requestCreateTag(QStringLiteral("-d"), QStringLiteral("v1"), QString());
    });
    ASSERT_TRUE(outcome.arrived);
    EXPECT_FALSE(outcome.ok);
    EXPECT_TRUE(refExists(repo, QStringLiteral("refs/tags/v1"))) << "v1 was deleted";
}

TEST(SessionCommands, BranchesAndTagsStillCreateAndDelete) {
    TempRepo repo;
    repo.write("a.txt", "one\n");
    repo.commitAll();

    RepoSession session;
    ASSERT_TRUE(openAndWait(session, repo));
    EXPECT_TRUE(runEdit(session, [&] {
                    session.requestCreateBranch(QStringLiteral("topic"), QStringLiteral("main"),
                                                RefKind::Local, false);
                }).ok);
    EXPECT_TRUE(refExists(repo, QStringLiteral("refs/heads/topic")));
    EXPECT_TRUE(
        runEdit(session, [&] { session.requestDeleteBranch(QStringLiteral("topic"), false); }).ok);
    EXPECT_FALSE(refExists(repo, QStringLiteral("refs/heads/topic")));

    EXPECT_TRUE(runEdit(session, [&] {
                    session.requestCreateTag(QStringLiteral("v2"), QStringLiteral("main"),
                                             QStringLiteral("release"));
                }).ok);
    EXPECT_TRUE(refExists(repo, QStringLiteral("refs/tags/v2")));
    EXPECT_TRUE(runEdit(session, [&] { session.requestDeleteTag(QStringLiteral("v2")); }).ok);
    EXPECT_FALSE(refExists(repo, QStringLiteral("refs/tags/v2")));
}

TEST(SessionCommands, DiscardingBeforeTheFirstCommitRemovesWhatWasStaged) {
    // `restore --source=HEAD` has no HEAD to read before the first commit,
    // and refused every staged file.
    TempRepo repo;
    repo.write("staged.txt", "new\n");
    repo.git({"add", "staged.txt"});
    repo.write("loose.txt", "untracked\n");

    RepoSession session;
    // There is no history to walk yet, so no walk to wait for: the discard
    // is queued behind the open, which is enough.
    session.open(repo.dir());
    const Outcome outcome = runEdit(session, [&] {
        session.requestDiscardPaths({QStringLiteral("staged.txt"), QStringLiteral("loose.txt")});
    });
    ASSERT_TRUE(outcome.arrived);
    EXPECT_TRUE(outcome.ok) << outcome.message.toStdString();
    EXPECT_FALSE(QFileInfo::exists(repo.dir() + QStringLiteral("/staged.txt")));
    EXPECT_FALSE(QFileInfo::exists(repo.dir() + QStringLiteral("/loose.txt")));
    EXPECT_FALSE(repo.inIndex(QStringLiteral("staged.txt")));
}

TEST(SessionCommands, DiscardingANewStagedFileAfterTheFirstCommitStillWorks) {
    TempRepo repo;
    repo.write("a.txt", "one\n");
    repo.commitAll();
    repo.write("a.txt", "two\n");
    repo.write("staged.txt", "new\n");
    repo.git({"add", "staged.txt"});

    RepoSession session;
    ASSERT_TRUE(openAndWait(session, repo));
    const Outcome outcome = runEdit(session, [&] {
        session.requestDiscardPaths({QStringLiteral("a.txt"), QStringLiteral("staged.txt")});
    });
    ASSERT_TRUE(outcome.arrived);
    EXPECT_TRUE(outcome.ok) << outcome.message.toStdString();
    EXPECT_EQ(repo.read("a.txt"), "one\n");
    EXPECT_FALSE(QFileInfo::exists(repo.dir() + QStringLiteral("/staged.txt")));
    EXPECT_FALSE(repo.inIndex(QStringLiteral("staged.txt")));
}

namespace {

/// `app` with `lib` as a submodule at lib's first commit, and lib one commit
/// further on since: what the submodule moves to when it is pulled.
void addMovedOnSubmodule(const TempRepo& app, const TempRepo& lib) {
    lib.write("f.txt", "one\n");
    lib.commitAll(QStringLiteral("one"));
    app.write("a.txt", "a\n");
    app.git({"-c", "protocol.file.allow=always", "submodule", "add", "-q", lib.dir(), "lib"});
    app.commitAll(QStringLiteral("add lib"));
    lib.write("f.txt", "two\n");
    lib.commitAll(QStringLiteral("two"));
}

gity::session::GitResult inSubmodule(const TempRepo& app, const QStringList& args) {
    return gity::session::GitProcess::run(app.dir() + QStringLiteral("/lib"), args);
}

} // namespace

TEST(SessionCommands, DiscardingASubmoduleBumpPutsTheSubmoduleBackDetached) {
    // `restore` resets what the parent records but leaves the submodule's
    // own checkout alone: the bump stayed, and Discard said it was done.
    TempRepo lib;
    TempRepo app;
    addMovedOnSubmodule(app, lib);
    const QString recorded = app.git({"rev-parse", "HEAD:lib"}).output.trimmed();
    ASSERT_TRUE(
        inSubmodule(app, {"-c", "protocol.file.allow=always", "pull", "-q", "origin", "main"})
            .ok());
    ASSERT_NE(inSubmodule(app, {"rev-parse", "HEAD"}).output.trimmed(), recorded);
    ASSERT_FALSE(app.git({"status", "--porcelain"}).output.trimmed().isEmpty());

    RepoSession session;
    ASSERT_TRUE(openAndWait(session, app));
    const Outcome outcome =
        runEdit(session, [&] { session.requestDiscardPaths({QStringLiteral("lib")}); });
    ASSERT_TRUE(outcome.arrived);
    EXPECT_TRUE(outcome.ok) << outcome.message.toStdString();
    EXPECT_EQ(inSubmodule(app, {"rev-parse", "HEAD"}).output.trimmed(), recorded);
    EXPECT_FALSE(inSubmodule(app, {"symbolic-ref", "-q", "HEAD"}).ok()) << "detached";
    EXPECT_TRUE(app.git({"status", "--porcelain"}).output.trimmed().isEmpty());
}

TEST(SessionCommands, UndoingASubmoduleDiscardMovesTheSubmoduleBackToo) {
    TempRepo lib;
    TempRepo app;
    addMovedOnSubmodule(app, lib);
    const QString recorded = app.git({"rev-parse", "HEAD:lib"}).output.trimmed();
    ASSERT_TRUE(
        inSubmodule(app, {"-c", "protocol.file.allow=always", "pull", "-q", "origin", "main"})
            .ok());
    const QString pulled = inSubmodule(app, {"rev-parse", "HEAD"}).output.trimmed();
    ASSERT_NE(pulled, recorded);

    RepoSession session;
    ASSERT_TRUE(openAndWait(session, app));
    ASSERT_TRUE(runEdit(session, [&] { session.requestDiscardPaths({QStringLiteral("lib")}); }).ok);
    ASSERT_EQ(inSubmodule(app, {"rev-parse", "HEAD"}).output.trimmed(), recorded);

    const Outcome undone = runEdit(session, [&] { session.requestUndo(); });
    ASSERT_TRUE(undone.arrived);
    EXPECT_TRUE(undone.ok) << undone.message.toStdString();
    EXPECT_EQ(inSubmodule(app, {"rev-parse", "HEAD"}).output.trimmed(), pulled)
        << "the bump is back in the submodule, not only in what the parent shows";
    EXPECT_FALSE(app.git({"status", "--porcelain"}).output.trimmed().isEmpty());

    const Outcome redone = runEdit(session, [&] { session.requestRedo(); });
    ASSERT_TRUE(redone.arrived);
    EXPECT_TRUE(redone.ok) << redone.message.toStdString();
    EXPECT_EQ(inSubmodule(app, {"rev-parse", "HEAD"}).output.trimmed(), recorded);
    EXPECT_TRUE(app.git({"status", "--porcelain"}).output.trimmed().isEmpty());
}

TEST(SessionCommands, UndoingACheckoutThatUpdatedSubmodulesMovesThemBack) {
    TempRepo lib;
    TempRepo app;
    addMovedOnSubmodule(app, lib);
    const QString older = app.git({"rev-parse", "HEAD:lib"}).output.trimmed();
    // A branch that records lib one commit on.
    app.git({"switch", "-q", "-c", "newer"});
    ASSERT_TRUE(
        inSubmodule(app, {"-c", "protocol.file.allow=always", "pull", "-q", "origin", "main"})
            .ok());
    app.commitAll(QStringLiteral("lib to two"));
    const QString newer = app.git({"rev-parse", "HEAD:lib"}).output.trimmed();
    ASSERT_NE(newer, older);
    app.git({"switch", "-q", "main"});
    app.git({"submodule", "update", "-q"});
    ASSERT_EQ(inSubmodule(app, {"rev-parse", "HEAD"}).output.trimmed(), older);

    RepoSession session;
    ASSERT_TRUE(openAndWait(session, app));
    ASSERT_TRUE(runEdit(session, [&] {
                    session.requestCheckout(QStringLiteral("newer"), RefKind::Local,
                                            RepoSession::LocalChanges::Keep, true);
                }).ok);
    ASSERT_EQ(inSubmodule(app, {"rev-parse", "HEAD"}).output.trimmed(), newer);

    const Outcome undone = runEdit(session, [&] { session.requestUndo(); });
    ASSERT_TRUE(undone.arrived);
    EXPECT_TRUE(undone.ok) << undone.message.toStdString();
    EXPECT_EQ(app.git({"symbolic-ref", "HEAD"}).output.trimmed(), "refs/heads/main");
    EXPECT_EQ(inSubmodule(app, {"rev-parse", "HEAD"}).output.trimmed(), older);
    EXPECT_TRUE(app.git({"status", "--porcelain"}).output.trimmed().isEmpty())
        << "left at newer's commit, the submodule shows as changed on main";
}

TEST(SessionCommands, DiscardingASubmoduleWithEditsOfItsOwnSaysSoAndKeepsThem) {
    // Its own files are its own working copy's to discard, not the parent's:
    // reported, not claimed as done, and not thrown away.
    TempRepo lib;
    TempRepo app;
    addMovedOnSubmodule(app, lib);
    const QString edited = app.dir() + QStringLiteral("/lib/f.txt");
    {
        QFile file(edited);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        file.write("edited\n");
    }

    RepoSession session;
    ASSERT_TRUE(openAndWait(session, app));
    const Outcome outcome =
        runEdit(session, [&] { session.requestDiscardPaths({QStringLiteral("lib")}); });
    ASSERT_TRUE(outcome.arrived);
    EXPECT_FALSE(outcome.ok);
    EXPECT_TRUE(outcome.message.contains(QStringLiteral("lib"))) << outcome.message.toStdString();
    QFile file(edited);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    EXPECT_EQ(file.readAll(), QByteArray("edited\n"));
}

namespace {

struct Cloned {
    bool finished = false;
    bool ok = false;
    QString summary;
    QString opened;
};

/// Clones `url` into `parent/copy` and waits for the clone to report, and for
/// the repository it opens.
Cloned cloneAndWait(const QString& url, const QString& parent) {
    // The submodules here are folders on disk, which git refuses to clone
    // from inside a submodule update unless told it may.
    qputenv("GIT_CONFIG_COUNT", "1");
    qputenv("GIT_CONFIG_KEY_0", "protocol.file.allow");
    qputenv("GIT_CONFIG_VALUE_0", "always");
    Cloned cloned;
    RepoSession session;
    QEventLoop loop;
    QObject::connect(&session, &RepoSession::networkFinished, &loop,
                     [&](const QString&, bool ok, const QString& summary, const QString&) {
                         cloned.finished = true;
                         cloned.ok = ok;
                         cloned.summary = summary;
                     });
    QObject::connect(&session, &RepoSession::cloneFinished, &loop, [&](const QString& path) {
        cloned.opened = path;
        loop.quit();
    });
    QTimer::singleShot(30000, &loop, &QEventLoop::quit);
    session.requestClone(url, parent, QStringLiteral("copy"));
    loop.exec();
    qunsetenv("GIT_CONFIG_COUNT");
    qunsetenv("GIT_CONFIG_KEY_0");
    qunsetenv("GIT_CONFIG_VALUE_0");
    return cloned;
}

} // namespace

TEST(SessionCommands, ACloneBringsItsSubmodulesAlong) {
    // A plain clone left an empty folder where each submodule goes.
    TempRepo lib;
    TempRepo app;
    addMovedOnSubmodule(app, lib);
    QTemporaryDir parent;

    const Cloned cloned = cloneAndWait(app.dir(), parent.path());
    ASSERT_TRUE(cloned.finished);
    EXPECT_TRUE(cloned.ok) << cloned.summary.toStdString();
    EXPECT_EQ(cloned.opened, parent.path() + QStringLiteral("/copy"));
    QFile file(parent.path() + QStringLiteral("/copy/lib/f.txt"));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly)) << "the submodule was not checked out";
    EXPECT_EQ(file.readAll(), QByteArray("one\n")) << "at the commit the parent records";
}

TEST(SessionCommands, ACloneWhoseSubmoduleCannotBeReachedStillOpens) {
    TempRepo lib;
    TempRepo app;
    addMovedOnSubmodule(app, lib);
    app.git({"config", "-f", ".gitmodules", "submodule.lib.url",
             app.dir() + QStringLiteral("/no-such-repository")});
    app.commitAll(QStringLiteral("lib moved away"));
    QTemporaryDir parent;

    const Cloned cloned = cloneAndWait(app.dir(), parent.path());
    ASSERT_TRUE(cloned.finished);
    EXPECT_FALSE(cloned.ok);
    EXPECT_TRUE(cloned.summary.contains(QStringLiteral("cloned into copy")))
        << cloned.summary.toStdString();
    EXPECT_EQ(cloned.opened, parent.path() + QStringLiteral("/copy")) << "opened all the same";
}

TEST(SessionCommands, ACommitChecksOutDetachedAndIsNamedByItsShortId) {
    TempRepo repo;
    repo.write("a.txt", "one\n");
    repo.commitAll(QStringLiteral("one"));
    const QString first = repo.head();
    repo.write("a.txt", "two\n");
    repo.commitAll(QStringLiteral("two"));

    RepoSession session;
    ASSERT_TRUE(openAndWait(session, repo));
    const Outcome outcome = runEdit(session, [&] {
        session.requestCheckout(first, RefKind::Detached, RepoSession::LocalChanges::Keep, false);
    });
    ASSERT_TRUE(outcome.arrived);
    EXPECT_TRUE(outcome.ok) << outcome.message.toStdString();
    EXPECT_EQ(repo.head(), first);
    EXPECT_FALSE(gity::session::GitProcess::run(repo.dir(), {"symbolic-ref", "-q", "HEAD"}).ok())
        << "detached";
    EXPECT_EQ(repo.read("a.txt"), "one\n");
    EXPECT_TRUE(outcome.message.contains(first.left(8)));
    EXPECT_FALSE(outcome.message.contains(first)) << outcome.message.toStdString();
}

TEST(SessionCommands, CancelStopsAFetchTheWorkerHasNotReportedStartingYet) {
    // Closing a tab cancels its network command at once — before the
    // worker's "started" has come back. That used to be ignored, and the
    // fetch ran to the end.
    TempRepo remote;
    remote.write("a.txt", "one\n");
    remote.commitAll();
    TempRepo repo;
    repo.write("b.txt", "one\n");
    repo.commitAll();
    repo.git({"remote", "add", "origin", remote.dir()});
    // A remote that takes its time to answer.
    repo.git({"config", "remote.origin.uploadpack", "sleep 10; git-upload-pack"});

    RepoSession session;
    ASSERT_TRUE(openAndWait(session, repo));
    bool arrived = false;
    bool ok = true;
    QEventLoop loop;
    QObject::connect(&session, &RepoSession::networkFinished, &loop,
                     [&](const QString&, bool succeeded, const QString&, const QString&) {
                         arrived = true;
                         ok = succeeded;
                         loop.quit();
                     });
    QTimer::singleShot(20000, &loop, &QEventLoop::quit);
    QElapsedTimer timer;
    timer.start();
    session.requestFetch(false);
    session.cancelNetwork();
    loop.exec();

    ASSERT_TRUE(arrived);
    EXPECT_FALSE(ok);
    EXPECT_LT(timer.elapsed(), 5000) << "the fetch ran to the end";
}

TEST(SessionCommands, ASecondCancelStopsTheFetchAskedForBetweenTheTwo) {
    // Each cancel lowers the flag again once what was queued before it has
    // run. The first one's lowering ran ahead of the second fetch, and
    // undid the second cancel: that fetch ran to the end.
    TempRepo remote;
    remote.write("a.txt", "one\n");
    remote.commitAll();
    TempRepo repo;
    repo.write("b.txt", "one\n");
    repo.commitAll();
    repo.git({"remote", "add", "origin", remote.dir()});
    repo.git({"config", "remote.origin.uploadpack", "sleep 10; git-upload-pack"});

    RepoSession session;
    ASSERT_TRUE(openAndWait(session, repo));
    int finished = 0;
    QEventLoop loop;
    QObject::connect(&session, &RepoSession::networkFinished, &loop,
                     [&](const QString&, bool, const QString&, const QString&) {
                         if (++finished == 2) {
                             loop.quit();
                         }
                     });
    QTimer::singleShot(30000, &loop, &QEventLoop::quit);
    QElapsedTimer timer;
    timer.start();
    session.requestFetch(false);
    session.cancelNetwork();
    session.requestFetch(false);
    session.cancelNetwork();
    loop.exec();

    ASSERT_EQ(finished, 2);
    EXPECT_LT(timer.elapsed(), 8000) << "the second fetch ran to the end";
}

namespace {

gity::session::PreviewPtr previewOf(RepoSession& session, gity::session::Preview::Kind kind) {
    gity::session::PreviewPtr preview;
    QEventLoop loop;
    const auto connection = QObject::connect(&session, &RepoSession::previewReady, &loop,
                                             [&](gity::session::PreviewPtr ready) {
                                                 preview = std::move(ready);
                                                 loop.quit();
                                             });
    QTimer::singleShot(20000, &loop, &QEventLoop::quit);
    session.requestPreview(kind);
    loop.exec();
    QObject::disconnect(connection);
    return preview;
}

} // namespace

TEST(SessionCommands, APushPreviewDescribesTheRemoteThePushGoesTo) {
    // Fetched from upstream, pushed to a fork. The upstream has moved on;
    // the fork has not. The preview compared with the upstream, called the
    // push rejected, and offered a force push — to the upstream.
    TempRepo upstream;
    upstream.write("a.txt", "one\n");
    upstream.commitAll();
    TempRepo fork;
    fork.git({"config", "receive.denyCurrentBranch", "ignore"});
    TempRepo repo;
    repo.git({"remote", "add", "upstream", upstream.dir()});
    repo.git({"remote", "add", "fork", fork.dir()});
    repo.git({"fetch", "-q", "upstream"});
    repo.git({"reset", "-q", "--hard", "upstream/main"});
    repo.git({"branch", "-q", "--set-upstream-to=upstream/main", "main"});
    repo.git({"config", "remote.pushDefault", "fork"});
    repo.git({"push", "-q", "fork", "main"});

    upstream.write("a.txt", "two\n");
    upstream.commitAll("upstream moves on");
    repo.git({"fetch", "-q", "upstream"});
    repo.write("b.txt", "mine\n");
    repo.commitAll("my work");

    RepoSession session;
    ASSERT_TRUE(openAndWait(session, repo));
    const auto preview = previewOf(session, gity::session::Preview::Kind::Push);
    ASSERT_TRUE(preview);
    EXPECT_TRUE(preview->problem.isEmpty()) << preview->problem.toStdString();
    EXPECT_EQ(preview->remote, QStringLiteral("fork"));
    EXPECT_EQ(preview->remoteBranch, QStringLiteral("main"));
    EXPECT_EQ(preview->outgoing, 1);
    EXPECT_EQ(preview->incoming, 0);
    EXPECT_TRUE(preview->leaseOid.isEmpty()) << "a force push was offered";
}

TEST(SessionCommands, AFirstPushToAForkIsPreviewedAsPublishingThere) {
    TempRepo upstream;
    upstream.write("a.txt", "one\n");
    upstream.commitAll();
    TempRepo fork;
    TempRepo repo;
    repo.git({"remote", "add", "upstream", upstream.dir()});
    repo.git({"remote", "add", "fork", fork.dir()});
    repo.git({"fetch", "-q", "upstream"});
    repo.git({"reset", "-q", "--hard", "upstream/main"});
    repo.git({"branch", "-q", "--set-upstream-to=upstream/main", "main"});
    repo.git({"config", "branch.main.pushRemote", "fork"});
    repo.write("b.txt", "mine\n");
    repo.commitAll("my work");

    RepoSession session;
    ASSERT_TRUE(openAndWait(session, repo));
    const auto preview = previewOf(session, gity::session::Preview::Kind::Push);
    ASSERT_TRUE(preview);
    EXPECT_TRUE(preview->newBranch);
    EXPECT_EQ(preview->remote, QStringLiteral("fork"));
    EXPECT_EQ(preview->outgoing, 1);
}

TEST(SessionCommands, ASupersededWalkSendsNothingIntoTheNewOne) {
    // The window empties its model and then asks for a filtered walk. Rows
    // the previous walk had already sent were still queued, and landed in
    // the emptied model ahead of the new walk's.
    TempRepo repo;
    for (int i = 0; i < 5; ++i) {
        repo.write("a.txt", std::to_string(i) + "\n");
        repo.commitAll(QStringLiteral("commit %1").arg(i));
    }

    RepoSession session;
    std::size_t rows = 0;
    int finishes = 0;
    QObject::connect(&session, &RepoSession::chunkReady, &session,
                     [&](gity::session::ChunkPtr chunk) { rows += chunk->rowCount(); });
    QEventLoop loop;
    QObject::connect(&session, &RepoSession::finished, &loop, [&](quint64, double, double, bool) {
        ++finishes;
        loop.quit();
    });

    session.open(repo.dir());
    // Long enough for the whole first walk to be sent, and to sit queued
    // here, unread, as it would behind a busy window.
    QThread::msleep(1000);
    session.requestFilter(gity::git::CommitFilter{});
    QTimer::singleShot(20000, &loop, &QEventLoop::quit);
    loop.exec();
    // Anything still to come from either walk.
    QTimer::singleShot(300, &loop, &QEventLoop::quit);
    loop.exec();

    EXPECT_EQ(rows, 5u) << "rows from the first walk reached the second";
    EXPECT_EQ(finishes, 1);
}
