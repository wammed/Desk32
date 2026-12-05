#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QProcess>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <array>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "core/EngineController.hpp"
#include "core/log/LogErrorCodes.hpp"
#include "core/log/LogService.hpp"
#include "engine/decoder/FFmpegAudioDecoder.hpp"
#include "engine/dsp/HighLowPassFilter.hpp"
#include "engine/dsp/ParametricEQ.hpp"
#include "engine/metadata/TrackMetadata.hpp"
#include "engine/render/RenderEngine.hpp"
#include "engine/render/RenderSequenceManager.hpp"
#include "engine/render/WavFileWriter.hpp"
#include "engine/workspace/WorkspaceManager.hpp"

using namespace desk32::engine::workspace;
using namespace desk32::engine::metadata;
using namespace desk32::engine::render;
using namespace desk32::engine::decoder;
using namespace desk32::core;
using namespace desk32::core::log;

namespace {

bool createTestWav(const QString &path, double sampleRate, size_t numFrames,
                   double freq = 440.0, double amp = 0.5) {
  WavFileWriter writer;
  if (!writer.open(path, sampleRate, WavBitDepth::Int24)) {
    return false;
  }
  std::vector<double> left(numFrames);
  std::vector<double> right(numFrames);
  for (size_t i = 0; i < numFrames; ++i) {
    const double t = static_cast<double>(i) / sampleRate;
    left[i] = amp * std::sin(2.0 * M_PI * freq * t);
    right[i] = amp * std::cos(2.0 * M_PI * freq * t);
  }
  const bool ok =
      writer.writeBlock(left.data(), right.data(), numFrames, false);
  writer.close();
  return ok;
}

bool createTestFlacViaFfmpeg(const QString &wavSrc, const QString &flacDst) {
  QProcess proc;
  proc.start(QStringLiteral("ffmpeg"),
             {QStringLiteral("-y"), QStringLiteral("-v"),
              QStringLiteral("quiet"), QStringLiteral("-i"), wavSrc,
              QStringLiteral("-c:a"), QStringLiteral("flac"), flacDst});
  return proc.waitForFinished(10000) && proc.exitCode() == 0 &&
         QFile::exists(flacDst);
}

QByteArray computeSha256(const QString &path) {
  QFile f(path);
  if (!f.open(QIODevice::ReadOnly))
    return {};
  QCryptographicHash h(QCryptographicHash::Sha256);
  h.addData(&f);
  return h.result().toHex();
}

} // namespace

class TestWorkspaceV381 : public QObject {
  Q_OBJECT

private slots:
  void initTestCase();
  void init();
  void cleanup();
  void cleanupTestCase();

  void testWorkspaceRegistrationAndPathConflict();
  void testStartupSingleWorkspaceAndReadOnlyMode();
  void testCrossProcessFlockAndLockedAccessBlock();
  void testImportTagLibProvenanceCollisionSymlinkHardlink();
  void testTagEditingCowCheckpointsDiffAuditionRollbackGc();
  void testRollbackPartialRecoveryFaultLogging();
  void testExternalModificationTwoStageDetection();
  void testDirectModeSampleRateFollowAndBypass();
  void testDeckLevelMatchPostTapAndOffsetFrames();
  void testAsyncAutoLevelMatchLufsAndLogUnits();
  void testPeq16BandsHpfLpfQMasterDspPresetAndPlaybackHistory();
  void testPhase4GapFixesRenameRollbackExternalReloadTargetedStopHardlink();
  void testWorkspaceAuditStereoOnlySelfCopyExternalAddAndLogOnlyIndex();
  void testUnregisterWorkspaceLifecycle();
  void testMissingOpenWorkspaceRootFailSafe();
  void testTrackLoadSymlinkAndNonStereoErrorReporting();
  void testTagLibDiagnosticsAggregationCacheAndExtensionGate();
  void testWatcherCoalescingOnBulkExternalDelete();

private:
  std::unique_ptr<QTemporaryDir> m_tempDir;
  QString m_dbPath;
  QString m_configPath;
};

void TestWorkspaceV381::initTestCase() {
  m_tempDir = std::make_unique<QTemporaryDir>();
  QVERIFY(m_tempDir->isValid());
  m_dbPath = m_tempDir->filePath("test_v381_log.sqlite");
  m_configPath = m_tempDir->filePath("test_v381_workspaces.json");

  LogService::instance().start(m_dbPath);
  RenderSequenceManager::instance().initialize(m_dbPath);
  RenderEngine::instance().setDatabasePath(m_dbPath);

  auto &ws = WorkspaceManager::instance();
  ws.setConfigFilePathForTesting(m_configPath);
  ws.resetForTesting();
  EngineController::instance().presetManager().setCustomRootPath(
      m_tempDir->filePath("presets"));
}

void TestWorkspaceV381::init() {
  WorkspaceManager::instance().setTestFaultCallback(nullptr);
  WorkspaceManager::instance().resetForTesting();
}

void TestWorkspaceV381::cleanup() {
  WorkspaceManager::instance().setTestFaultCallback(nullptr);
  WorkspaceManager::instance().closeWorkspaceForShutdown();
  RenderEngine::instance().setWorkspacePath(QString());
}

void TestWorkspaceV381::cleanupTestCase() {
  RenderEngine::instance().stop();
  WorkspaceManager::instance().resetForTesting();
  RenderSequenceManager::instance().close();
  LogService::instance().stop();
  m_tempDir.reset();
}

void TestWorkspaceV381::testWorkspaceRegistrationAndPathConflict() {
  auto &ws = WorkspaceManager::instance();
  const QString parentDir = m_tempDir->filePath("ws_reg_parent");
  const QString childDir = parentDir + "/nested_child";
  const QString siblingDir = m_tempDir->filePath("ws_reg_sibling");
  const QString filePath = m_tempDir->filePath("not_a_dir.txt");
  QDir().mkpath(childDir);
  QDir().mkpath(siblingDir);
  {
    QFile f(filePath);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("x");
  }

  QString err;
  // Non-directory / non-existent rejected
  QVERIFY(!ws.registerWorkspace(filePath, err));
  QVERIFY(!ws.registerWorkspace(m_tempDir->filePath("nonexistent_ws"), err));
  QVERIFY(!ws.registerWorkspace(QStringLiteral("relative/ws"), err));

  // Register parent -> succeeds
  QVERIFY2(ws.registerWorkspace(parentDir, err), qPrintable(err));
  // Re-register same path -> succeeds (idempotent) or clear, but let's verify
  // child inside parent rejected
  QVERIFY(!ws.registerWorkspace(childDir, err));

  // Distinct sibling -> succeeds
  QVERIFY2(ws.registerWorkspace(siblingDir, err), qPrintable(err));

  // Now test reverse: register child first, then enclosing parent must be
  // rejected
  ws.resetForTesting();
  const QString child2 = m_tempDir->filePath("ws_rev/sub/leaf");
  const QString parent2 = m_tempDir->filePath("ws_rev");
  QDir().mkpath(child2);
  QVERIFY2(ws.registerWorkspace(child2, err), qPrintable(err));
  QVERIFY(!ws.registerWorkspace(parent2, err));
}

void TestWorkspaceV381::testStartupSingleWorkspaceAndReadOnlyMode() {
  auto &ws = WorkspaceManager::instance();
  const QString wsA = m_tempDir->filePath("single_ws_a");
  const QString wsB = m_tempDir->filePath("single_ws_b");
  const QString wsC = m_tempDir->filePath("single_ws_c");
  QDir().mkpath(wsA);
  QDir().mkpath(wsB);
  QDir().mkpath(wsC);

  QString err;
  QVERIFY(ws.registerWorkspace(wsA, err));
  QVERIFY(ws.registerWorkspace(wsB, err));

  // Startup default: unselected Read-Only, eligible for 1 open in session
  QVERIFY(!ws.hasOpenWorkspace());
  QVERIFY(ws.isReadOnlyMode());
  QVERIFY(!ws.isSelectionFinalized());
  QVERIFY(ws.canOpenWorkspaceInSession());
  QVERIFY(ws.isPathBlockedByLockedWorkspace(wsA + "/track.wav"));
  QVERIFY(ws.isPathBlockedByLockedWorkspace(wsB + "/track.wav"));

  // Mid-session 1st open -> A is Open, B is Locked, session is now finalized
  QVERIFY2(ws.openWorkspace(wsA, err), qPrintable(err));
  QVERIFY(ws.hasOpenWorkspace());
  QVERIFY(!ws.isReadOnlyMode());
  QVERIFY(ws.isSelectionFinalized());
  QVERIFY(!ws.canOpenWorkspaceInSession());
  QCOMPARE(QDir::cleanPath(ws.openWorkspacePath()), QDir::cleanPath(wsA));

  auto list = ws.listRegisteredWorkspaces();
  QCOMPARE(list.size(), size_t(2));
  for (const auto &info : list) {
    if (QDir::cleanPath(info.path) == QDir::cleanPath(wsA)) {
      QCOMPARE(info.lockState, WorkspaceLockState::Open);
    } else {
      QCOMPARE(info.lockState, WorkspaceLockState::Locked);
    }
  }

  // Mid-session switching or registering-and-opening another workspace without
  // restart must be refused
  QVERIFY(!ws.openWorkspace(wsB, err));
  QVERIFY(!ws.registerAndOpenWorkspace(wsC, err));
  QVERIFY(!QDir(wsC + "/.desk32").exists());

  // Unregistering open workspace A transitions to Read-Only, but session stays
  // finalized (cannot open B without restart)
  QVERIFY2(ws.unregisterWorkspace(wsA, err), qPrintable(err));
  QVERIFY(!ws.hasOpenWorkspace());
  QVERIFY(ws.isReadOnlyMode());
  QVERIFY(ws.isSelectionFinalized());
  QVERIFY(!ws.canOpenWorkspaceInSession());
  QVERIFY(!ws.openWorkspace(wsB, err));

  // Simulate restart -> eligible again -> registerAndOpen C mid-session
  // succeeds once
  ws.simulateAppRestartForTesting();
  QVERIFY(!ws.isSelectionFinalized());
  QVERIFY(ws.canOpenWorkspaceInSession());
  QVERIFY2(ws.registerAndOpenWorkspace(wsC, err), qPrintable(err));
  QCOMPARE(QDir::cleanPath(ws.openWorkspacePath()), QDir::cleanPath(wsC));
  QVERIFY(!ws.canOpenWorkspaceInSession());
  QVERIFY(!ws.openWorkspace(wsB, err));

  // Simulate restart -> open B (now C is Locked, B is Open)
  ws.simulateAppRestartForTesting();
  QVERIFY2(ws.openWorkspace(wsB, err), qPrintable(err));
  QCOMPARE(QDir::cleanPath(ws.openWorkspacePath()), QDir::cleanPath(wsB));
  QVERIFY(!ws.isPathBlockedByLockedWorkspace(wsB + "/track.wav"));
  QVERIFY(ws.isPathBlockedByLockedWorkspace(wsC + "/track.wav"));

  // Simulate restart -> explicit Read-Only lock finalizes session and prevents
  // subsequent open without restart
  ws.simulateAppRestartForTesting();
  ws.enterReadOnlyMode();
  QVERIFY(!ws.hasOpenWorkspace());
  QVERIFY(ws.isReadOnlyMode());
  QVERIFY(ws.isSelectionFinalized());
  QVERIFY(!ws.canOpenWorkspaceInSession());
  QVERIFY(!ws.openWorkspace(wsB, err));
  QVERIFY(ws.isPathBlockedByLockedWorkspace(wsB + "/track.wav"));
  QVERIFY(ws.isPathBlockedByLockedWorkspace(wsC + "/track.wav"));
}

void TestWorkspaceV381::testCrossProcessFlockAndLockedAccessBlock() {
  auto &ws = WorkspaceManager::instance();
  EngineController &ctrl = EngineController::instance();
  QVERIFY(ctrl.initialize(true));

  const QString ws1 = m_tempDir->filePath("lock_ws_1");
  const QString ws2 = m_tempDir->filePath("lock_ws_2");
  QDir().mkpath(ws1 + "/.desk32");
  QDir().mkpath(ws2);
  const QString ws1Track = ws1 + "/locked_track.wav";
  QVERIFY(createTestWav(ws1Track, 48000.0, 2400));

  QString err;
  QVERIFY(ws.registerWorkspace(ws1, err));
  QVERIFY(ws.registerAndOpenWorkspace(ws2, err));

  // Locked workspace access block (§2.5): ws1 is Locked while ws2 is Open
  QVERIFY(!ctrl.loadTrack("A", ws1Track));
  QVERIFY(!ctrl.startFolderSession("A", ws1, {}));
  const auto impRes = ws.importFile(ws1Track);
  QCOMPARE(impRes.status, ImportResultStatus::Failed);

  // Cross-process flock(2) mutual exclusion via child process
  const QString lockFile = ws1 + "/.desk32/workspace.lock";
  int pipeFds[2]{-1, -1};
  int readyPipe[2]{-1, -1};
  QCOMPARE(::pipe(pipeFds), 0);
  QCOMPARE(::pipe(readyPipe), 0);

  pid_t pid = ::fork();
  QVERIFY(pid >= 0);
  if (pid == 0) {
    ::close(pipeFds[1]);
    ::close(readyPipe[0]);
    const int lfd =
        ::open(lockFile.toUtf8().constData(), O_CREAT | O_RDWR, 0644);
    const int flk = (lfd >= 0) ? ::flock(lfd, LOCK_EX | LOCK_NB) : -1;
    char b = (flk == 0) ? '1' : '0';
    (void)::write(readyPipe[1], &b, 1);
    ::close(readyPipe[1]);
    // Wait until parent closes pipeFds[0]
    char dummy = 0;
    (void)::read(pipeFds[0], &dummy, 1);
    if (lfd >= 0) {
      ::flock(lfd, LOCK_UN);
      ::close(lfd);
    }
    ::close(pipeFds[0]);
    ::_exit(0);
  }

  ::close(pipeFds[0]);
  ::close(readyPipe[1]);
  char childAck = 0;
  QCOMPARE(::read(readyPipe[0], &childAck, 1), ssize_t(1));
  ::close(readyPipe[0]);
  QCOMPARE(childAck, '1');

  // While child holds flock, parent MUST detect InUse and fail to open ws1
  QVERIFY(ws.isWorkspaceInUseByOtherProcess(ws1));
  QVERIFY(!ws.openWorkspace(ws1, err));

  // Release child process -> flock released -> after restart parent CAN open
  // ws1
  ::close(pipeFds[1]);
  int status = 0;
  ::waitpid(pid, &status, 0);

  ws.simulateAppRestartForTesting();
  QVERIFY(!ws.isWorkspaceInUseByOtherProcess(ws1));
  QVERIFY2(ws.openWorkspace(ws1, err), qPrintable(err));
  QVERIFY(ws.hasOpenWorkspace());
}

void TestWorkspaceV381::testImportTagLibProvenanceCollisionSymlinkHardlink() {
  auto &ws = WorkspaceManager::instance();
  const QString wsDir = m_tempDir->filePath("import_ws");
  const QString srcDir = m_tempDir->filePath("import_src");
  QDir().mkpath(wsDir);
  QDir().mkpath(srcDir);

  QString err;
  QVERIFY2(ws.registerAndOpenWorkspace(wsDir, err), qPrintable(err));

  const QString srcWav = srcDir + "/orig_song.wav";
  QVERIFY(createTestWav(srcWav, 48000.0, 4800, 440.0));
  const QByteArray origWavSha = computeSha256(srcWav);

  const QString srcFlac = srcDir + "/orig_song.flac";
  QVERIFY(createTestFlacViaFfmpeg(srcWav, srcFlac));
  const QByteArray origFlacSha = computeSha256(srcFlac);

  // 1. Symlink rejection
  const QString symPath = srcDir + "/sym_song.wav";
  QVERIFY(QFile::link(srcWav, symPath));
  const auto symRes = ws.importFile(symPath);
  QCOMPARE(symRes.status, ImportResultStatus::Failed);

  // 2. Hardlink (st_nlink >= 2) rejection
  const QString hardSrc = srcDir + "/hard_song.wav";
  QCOMPARE(::link(srcWav.toUtf8().constData(), hardSrc.toUtf8().constData()),
           0);
  const auto hardRes = ws.importFile(hardSrc);
  QCOMPARE(hardRes.status, ImportResultStatus::Failed);
  QFile::remove(hardSrc); // restore nlink == 1 on srcWav

  // 3. Normal transactional import with TagLib provenance embedding & original
  // immutability
  const auto wavRes = ws.importFile(srcWav);
  QCOMPARE(wavRes.status, ImportResultStatus::Imported);
  QVERIFY(wavRes.provenanceEmbedded);
  QCOMPARE(wavRes.originalSha256, QString::fromLatin1(origWavSha));
  // Original file SHA-256 MUST be identical (read-only guarantee)
  QCOMPARE(computeSha256(srcWav), origWavSha);

  const auto flacRes = ws.importFile(srcFlac);
  QCOMPARE(flacRes.status, ImportResultStatus::Imported);
  QVERIFY(flacRes.provenanceEmbedded);
  QCOMPARE(computeSha256(srcFlac), origFlacSha);

  // Verify provenance tags persisted inside workspace copies
  const auto readWavMeta =
      MetadataReader::parseTags(wavRes.destPath.toStdString());
  QVERIFY(readWavMeta.hasProvenance);
  QVERIFY(readWavMeta.provenanceValid);
  QCOMPARE(QString::fromStdString(readWavMeta.provenanceMarker),
           QString::fromLatin1(TrackMetadata::PROVENANCE_MARKER_V1));
  QCOMPARE(QString::fromStdString(readWavMeta.provenanceOriginalSha256),
           QString::fromLatin1(origWavSha));
  QVERIFY(!readWavMeta.provenanceOriginalPath.empty());
  QVERIFY(!readWavMeta.provenanceCopyTimestamp.empty());

  const auto readFlacMeta =
      MetadataReader::parseTags(flacRes.destPath.toStdString());
  QVERIFY(readFlacMeta.hasProvenance);
  QVERIFY(readFlacMeta.provenanceValid);
  QCOMPARE(QString::fromStdString(readFlacMeta.provenanceMarker),
           QString::fromLatin1(TrackMetadata::PROVENANCE_MARKER_V1));
  QCOMPARE(QString::fromStdString(readFlacMeta.provenanceOriginalSha256),
           QString::fromLatin1(origFlacSha));

  // 4. Duplicate import of exact same source file -> SkippedIdentical (no
  // duplicate file created)
  const auto dupSame = ws.importFile(srcWav);
  QCOMPARE(dupSame.status, ImportResultStatus::SkippedIdentical);
  QCOMPARE(ws.listWorkspaceFiles().size(), size_t(2));

  // 5. Same filename with different audio contents -> Conflict (non-overwrite)
  QVERIFY(createTestWav(srcWav, 48000.0, 4800, 880.0));
  const QByteArray wsBeforeConflictSha = computeSha256(wavRes.destPath);
  const auto conflictRes = ws.importFile(srcWav);
  QCOMPARE(conflictRes.status, ImportResultStatus::Conflict);
  QCOMPARE(computeSha256(wavRes.destPath), wsBeforeConflictSha);

  // 6. Provenance property embedding support check (non-taggable container vs
  // TagLib-supported formats)
  const QString nonTaggable = srcDir + "/unsupported_container.bin";
  {
    QFile nf(nonTaggable);
    QVERIFY(nf.open(QIODevice::WriteOnly));
    nf.write("RAW_BYTES", 9);
  }
  QVERIFY(!MetadataReader::supportsPropertyEmbedding(nonTaggable.toStdString()));
  QVERIFY(MetadataReader::supportsPropertyEmbedding(
      flacRes.destPath.toStdString()));
  QVERIFY(
      MetadataReader::supportsPropertyEmbedding(wavRes.destPath.toStdString()));
}

void TestWorkspaceV381::testTagEditingCowCheckpointsDiffAuditionRollbackGc() {
  auto &ws = WorkspaceManager::instance();
  EngineController &ctrl = EngineController::instance();
  QVERIFY(ctrl.initialize(true));

  const QString wsDir = m_tempDir->filePath("cow_save_ws");
  const QString srcDir = m_tempDir->filePath("cow_src");
  QDir().mkpath(wsDir);
  QDir().mkpath(srcDir);

  QString err;
  QVERIFY2(ws.registerAndOpenWorkspace(wsDir, err), qPrintable(err));

  const QString srcWav = srcDir + "/master_piece.wav";
  QVERIFY(createTestWav(srcWav, 48000.0, 4800, 440.0));
  const QString srcFlac = srcDir + "/master_piece.flac";
  QVERIFY(createTestFlacViaFfmpeg(srcWav, srcFlac));

  const auto imp = ws.importFile(srcFlac);
  QCOMPARE(imp.status, ImportResultStatus::Imported);

  // Set initial tags and Save 1
  TrackMetadata m1;
  m1.title = "First Movement";
  m1.artist = "Studio Ensemble";
  m1.album = "Session One";
  m1.trackNumber = 1;
  QVERIFY2(ws.editFileTags("master_piece.flac", m1, err), qPrintable(err));

  QString save1Id;
  QVERIFY2(ws.createSave("Take 1", save1Id, err), qPrintable(err));
  QVERIFY(!save1Id.isEmpty());

  // Edit tags again -> triggers Copy-on-Write lazy evacuation to
  // .desk32/objects/
  TrackMetadata m2 = m1;
  m2.title = "First Movement (Remastered)";
  m2.trackNumber = 2;
  QVERIFY2(ws.editFileTags("master_piece.flac", m2, err), qPrintable(err));

  // Verify UI tag roundtrip (editFileTagsFromUi ->
  // getFileDetails/getWorkspaceFiles metadata map)
  QVariantMap uiTags;
  uiTags["title"] = QStringLiteral("First Movement (Remastered)");
  uiTags["artist"] = QStringLiteral("Studio Ensemble");
  uiTags["album"] = QStringLiteral("Session One");
  uiTags["trackNumber"] = 2;
  uiTags["dateOrYear"] = QStringLiteral("2026");
  uiTags["genre"] = QStringLiteral("Classical");
  QVERIFY2(ws.editFileTagsFromUi("master_piece.flac", uiTags),
           qPrintable(ws.lastError()));

  const QVariantMap detailsAfterUi = ws.getFileDetails("master_piece.flac");
  const QVariantMap detailsMeta = detailsAfterUi.value("metadata").toMap();
  QCOMPARE(detailsMeta.value("title").toString(),
           QString("First Movement (Remastered)"));
  QCOMPARE(detailsMeta.value("artist").toString(), QString("Studio Ensemble"));
  QCOMPARE(detailsMeta.value("album").toString(), QString("Session One"));
  QCOMPARE(detailsMeta.value("trackNumber").toInt(), 2);
  QCOMPARE(detailsMeta.value("dateOrYear").toString(), QString("2026"));
  QCOMPARE(detailsMeta.value("genre").toString(), QString("Classical"));

  const QVariantList filesAfterUi = ws.getWorkspaceFiles("");
  QCOMPARE(filesAfterUi.size(), 1);
  const QVariantMap listMeta =
      filesAfterUi.first().toMap().value("metadata").toMap();
  QCOMPARE(listMeta.value("title").toString(),
           QString("First Movement (Remastered)"));
  QCOMPARE(listMeta.value("artist").toString(), QString("Studio Ensemble"));

  QString save2Id;
  QVERIFY2(ws.createSave("Take 2", save2Id, err), qPrintable(err));
  QVERIFY(!save2Id.isEmpty());

  // Diff Save 1 vs Save 2 -> must detect Modified + exact title diff
  const SaveComparisonResult diff = ws.compareSaves(save1Id, save2Id);
  QVERIFY2(diff.valid, qPrintable(diff.errorMessage));
  QCOMPARE(diff.modifiedCount, 1);
  QVERIFY(!diff.diffs.empty());
  bool foundTitleDiff = false;
  for (const auto &td : diff.diffs[0].tagDiffs) {
    if (td.key == "TITLE") {
      QCOMPARE(td.beforeValue, QString("First Movement"));
      QCOMPARE(td.afterValue, QString("First Movement (Remastered)"));
      foundTitleDiff = true;
    }
  }
  QVERIFY(foundTitleDiff);

  // Audition Take 1 file
  QString auditionPath;
  QVERIFY2(ws.resolveSavedTrackForAudition(save1Id, "master_piece.flac",
                                           auditionPath, err),
           qPrintable(err));
  QVERIFY(QFile::exists(auditionPath));
  const auto audMeta = MetadataReader::parseTags(auditionPath.toStdString());
  QCOMPARE(QString::fromStdString(audMeta.title), QString("First Movement"));

  // Make an unsaved tag edit so adoptSave creates an automatic pre-rollback
  // checkpoint, start playing on Deck A, then perform rollback ->
  // StopPlaybackCallback stops playback and auto-save is created
  TrackMetadata m3 = m2;
  m3.title = "First Movement (Unsaved Draft)";
  QVERIFY2(ws.editFileTags("master_piece.flac", m3, err), qPrintable(err));

  QVERIFY(ctrl.loadTrack("A", wsDir + "/master_piece.flac"));
  ctrl.play("A");
  QCOMPARE(ctrl.deckManager()->deck('A')->state(),
           desk32::engine::deck::TransportState::Playing);

  const RollbackResult rb = ws.adoptSave(save1Id);
  QVERIFY2(rb.success, qPrintable(rb.errorMessage));
  QVERIFY(!rb.autoSaveId.isEmpty());
  QCOMPARE(ctrl.deckManager()->deck('A')->state(),
           desk32::engine::deck::TransportState::Stopped);

  // Live title restored to "First Movement"
  const auto liveAfterRb =
      MetadataReader::parseTags((wsDir + "/master_piece.flac").toStdString());
  QCOMPARE(QString::fromStdString(liveAfterRb.title),
           QString("First Movement"));

  // Delete saves (Save 2 + autoSave) -> saveStoreTotalBytes drops as deleteSave
  // invokes GC, and Save 1 objects remain protected; explicit
  // runGarbageCollection cleans any orphan objects.
  const qint64 bytesBeforeDelete = ws.saveStoreTotalBytes();
  QVERIFY(bytesBeforeDelete > 0);
  QVERIFY(ws.deleteSave(save2Id, err));
  QVERIFY(ws.deleteSave(rb.autoSaveId, err));
  QVERIFY(ws.saveStoreTotalBytes() < bytesBeforeDelete);

  // Create an unreferenced orphan object and verify runGarbageCollection
  // removes it
  const QString orphanObj = wsDir + "/.desk32/objects/0000orphan_test_hash";
  {
    QFile of(orphanObj);
    QVERIFY(of.open(QIODevice::WriteOnly));
    of.write("orphan");
  }
  const int removed = ws.runGarbageCollection();
  QVERIFY(removed >= 1);
  QVERIFY(!QFile::exists(orphanObj));
}

void TestWorkspaceV381::testRollbackPartialRecoveryFaultLogging() {
  auto &ws = WorkspaceManager::instance();
  const QString wsDir = m_tempDir->filePath("fault_rb_ws");
  const QString srcDir = m_tempDir->filePath("fault_src");
  QDir().mkpath(wsDir);
  QDir().mkpath(srcDir);

  QString err;
  QVERIFY(ws.registerAndOpenWorkspace(wsDir, err));

  const QString w1 = srcDir + "/t1.wav";
  QVERIFY(createTestWav(w1, 48000.0, 2400, 440.0));
  QCOMPARE(ws.importFile(w1).status, ImportResultStatus::Imported);

  QString s1;
  QVERIFY(ws.createSave("S1", s1, err));

  // Modify file content via external edit / delete & re-import or another track
  QVERIFY(createTestWav(srcDir + "/t2.wav", 48000.0, 2400, 880.0));
  QCOMPARE(ws.importFile(srcDir + "/t2.wav").status,
           ImportResultStatus::Imported);

  // Remove extra t2.wav succeeds, then inject fault on restoring t1.wav ->
  // recovery of t2.wav faults -> partialRecovery == true!
  ws.setTestFaultCallback(
      [](WorkspaceFaultPoint pt, const QString &detailPath) -> bool {
        if (pt == WorkspaceFaultPoint::DuringRollbackApply &&
            detailPath == "t1.wav") {
          return true;
        }
        return pt == WorkspaceFaultPoint::DuringRollbackRecover;
      });

  const RollbackResult rb = ws.adoptSave(s1);
  QVERIFY(!rb.success);
  QVERIFY(rb.partialRecovery);
  ws.setTestFaultCallback(nullptr);

  LogService::instance().flush();
  QVariantMap f;
  f["category"] = "Workspace";
  f["status"] = "Failed";
  const auto logs = LogService::instance().fetchLogs(f);
  bool found7013 = false;
  for (const auto &l : logs) {
    if (l.toMap().value("errorCode").toInt() ==
        ErrorCode::WorkspacePartialRecovery) {
      found7013 = true;
      break;
    }
  }
  QVERIFY(found7013);
}

void TestWorkspaceV381::testExternalModificationTwoStageDetection() {
  auto &ws = WorkspaceManager::instance();
  const QString wsDir = m_tempDir->filePath("ext_mod_ws");
  const QString srcDir = m_tempDir->filePath("ext_mod_src");
  QDir().mkpath(wsDir);
  QDir().mkpath(srcDir);

  QString err;
  QVERIFY(ws.registerAndOpenWorkspace(wsDir, err));

  const QString w1 = srcDir + "/watch_me.wav";
  QVERIFY(createTestWav(w1, 48000.0, 2400, 440.0));
  const auto imp = ws.importFile(w1);
  QCOMPARE(imp.status, ImportResultStatus::Imported);

  QSignalSpy modSpy(&ws, &WorkspaceManager::externalModificationDetected);

  // Externally tamper with file inside open workspace outside Desk32
  {
    QFile f(imp.destPath);
    QVERIFY(f.open(QIODevice::Append));
    f.write("TAMPER");
  }
  const QByteArray tamperedSha = computeSha256(imp.destPath);

  const QStringList detected = ws.verifyWorkspaceIntegrity();
  QVERIFY(!detected.isEmpty());
  QVERIFY(modSpy.count() >= 1);
  QVERIFY(ws.externalModificationCount() >= 1);

  // Must NOT auto-repair tampered file (§2.5)
  QCOMPARE(computeSha256(imp.destPath), tamperedSha);
}

void TestWorkspaceV381::testDirectModeSampleRateFollowAndBypass() {
  EngineController &ctrl = EngineController::instance();
  QVERIFY(ctrl.initialize(true));

  const QString dir = m_tempDir->filePath("direct_mode_tracks");
  QDir().mkpath(dir);
  const QString wav96 = dir + "/sine_96k.wav";
  QVERIFY(createTestWav(wav96, 96000.0, 96000, 1000.0, 0.5));

  QVERIFY(ctrl.loadTrack("A", wav96));
  QCOMPARE(ctrl.graphSampleRate(), 48000.0);

  // Enable Direct Mode -> sample rate must follow active Deck A track (96000
  // Hz)
  ctrl.setDirectModeEnabled(true);
  QVERIFY(ctrl.isDirectModeEnabled());
  QCOMPARE(ctrl.graphSampleRate(), 96000.0);
  QCOMPARE(ctrl.audioOutput()->diagnostics().requestedSampleRate,
           uint32_t(96000));
  QVERIFY(ctrl.lastRenegotiationSilenceMs() >= 0.0);

  // Verify Direct Mode bypasses DSP (e.g. PEQ +12 dB) & software Master Gain
  // (0.1)
  ctrl.setPeqBand(false, 8, 1000.0, 12.0, 1.0, 0, true);
  ctrl.setPeqBand(true, 8, 1000.0, 12.0, 1.0, 0, true);
  ctrl.setPeqBypassed(false);
  ctrl.setMasterGain(0.1);

  ctrl.play("A");
  auto *deckA = ctrl.deckManager()->deck('A');
  QTRY_VERIFY_WITH_TIMEOUT(deckA->worker().ringBuffer().availableRead() >= 2048,
                           3000);

  std::vector<float> directPcm(1024 * 2, 0.0f);
  ctrl.renderOfflineBlock(directPcm.data(), 1024);
  double directPeak = 0.0;
  for (float s : directPcm)
    directPeak = std::max(directPeak, std::abs(static_cast<double>(s)));
  // Sine amplitude was 0.5 -> unattenuated by 0.1 master gain and unboosted by
  // +12 dB PEQ
  QVERIFY2(directPeak > 0.35 && directPeak < 0.65,
           qPrintable(QString("directPeak=%1").arg(directPeak)));

  // Turn Direct Mode OFF -> graph rate reverts to 48000, software gain 0.1
  // takes effect
  ctrl.setDirectModeEnabled(false);
  QCOMPARE(ctrl.graphSampleRate(), 48000.0);
  QTRY_VERIFY_WITH_TIMEOUT(deckA->worker().ringBuffer().availableRead() >= 2048,
                           3000);
  std::vector<float> nonDirectPcm(1024 * 2, 0.0f);
  for (int i = 0; i < 8; ++i) {
    ctrl.renderOfflineBlock(nonDirectPcm.data(), 1024);
  }
  double nonDirectPeak = 0.0;
  for (float s : nonDirectPcm)
    nonDirectPeak = std::max(nonDirectPeak, std::abs(static_cast<double>(s)));
  QVERIFY2(nonDirectPeak < 0.25,
           qPrintable(QString("nonDirectPeak=%1").arg(nonDirectPeak)));

  ctrl.stop("A");
  ctrl.setMasterGain(1.0);
  ctrl.setPeqBypassed(true);
}

void TestWorkspaceV381::testDeckLevelMatchPostTapAndOffsetFrames() {
  EngineController &ctrl = EngineController::instance();
  QVERIFY(ctrl.initialize(true));

  const QString dir = m_tempDir->filePath("level_match_tracks");
  QDir().mkpath(dir);
  const QString wav = dir + "/tone.wav";
  QVERIFY(createTestWav(wav, 48000.0, 48000, 440.0, 0.5));
  QVERIFY(ctrl.loadTrack("A", wav));

  ctrl.setDeckOffsetFrames("A", 1234);
  QCOMPARE(ctrl.getDeckOffsetFrames("A"), qint64(1234));
  QCOMPARE(ctrl.getDeckState("A").value("offsetFrames").toLongLong(),
           qint64(1234));

  ctrl.setDeckLevelMatchDb("A", -12.0);
  QCOMPARE(ctrl.getDeckLevelMatchDb("A"), -12.0);
  QCOMPARE(ctrl.getDeckState("A").value("levelMatchDb").toDouble(), -12.0);

  ctrl.setMasterGain(0.5);
  ctrl.play("A");
  auto *deckA = ctrl.deckManager()->deck('A');
  QTRY_VERIFY_WITH_TIMEOUT(deckA->worker().ringBuffer().availableRead() >= 2048,
                           3000);
  std::vector<float> buf(1024 * 2, 0.0f);
  for (int i = 0; i < 8; ++i) {
    ctrl.renderOfflineBlock(buf.data(), 1024);
  }

  // Render Tap Peak MUST still reflect ~0.5 (post Master Chain, PRE Master Gain
  // & Level Match)
  const double tapPeak = ctrl.renderTapPeakL();
  const double outPeak = ctrl.masterPeakL();
  QVERIFY2(tapPeak > 0.40 && tapPeak < 0.55,
           qPrintable(QString("tapPeak=%1").arg(tapPeak)));
  // Out peak reflects 0.5 * 0.5 * 10^(-12/20) (~0.063)
  QVERIFY2(outPeak > 0.03 && outPeak < 0.12,
           qPrintable(QString("outPeak=%1").arg(outPeak)));

  ctrl.stop("A");
  ctrl.setDeckLevelMatchDb("A", 0.0);
  ctrl.setMasterGain(1.0);
}

void TestWorkspaceV381::testAsyncAutoLevelMatchLufsAndLogUnits() {
  EngineController &ctrl = EngineController::instance();
  QVERIFY(ctrl.initialize(true));

  const QString dir = m_tempDir->filePath("async_lufs_match");
  QDir().mkpath(dir);
  // Ref: 0.5 amplitude (997 Hz @ 48 kHz), Target: 0.25 amplitude (-6.02 dB
  // quieter -> expected +6.02 dB trim)
  const QString refWav = dir + "/ref.wav";
  const QString tgtWav = dir + "/tgt.wav";
  QVERIFY(createTestWav(refWav, 48000.0, 48000 * 2, 997.0, 0.5));
  QVERIFY(createTestWav(tgtWav, 48000.0, 48000 * 2, 997.0, 0.25));

  QVERIFY(ctrl.loadTrack("A", refWav));
  QVERIFY(ctrl.loadTrack("B", tgtWav));
  ctrl.setDeckLevelMatchDb("A", 0.0);
  ctrl.setDeckLevelMatchDb("B", 0.0);

  bool completed = false;
  bool completedOk = false;
  auto conn = connect(&ctrl, &EngineController::levelMatchCompleted, this,
                      [&](bool ok, const QString &) {
                        completed = true;
                        completedOk = ok;
                      });

  ctrl.startAutoLevelMatch("A", QStringList{"B"});
  QTRY_VERIFY_WITH_TIMEOUT(completed, 5000);
  disconnect(conn);

  QVERIFY(completedOk);
  QVERIFY(!ctrl.isLevelMatchInProgress());
  const double trimB = ctrl.getDeckLevelMatchDb("B");
  QVERIFY2(std::abs(trimB - 6.02) < 0.25,
           qPrintable(QString("trimB=%1").arg(trimB)));

  // Verify LogService recorded LUFS (not dBFS) for AutoLevelMatch
  QVariantMap filter;
  filter["category"] = QStringLiteral("Deck");
  filter["operation"] = QStringLiteral("AutoLevelMatch");
  QTRY_VERIFY_WITH_TIMEOUT(!LogService::instance().fetchLogs(filter).isEmpty(),
                           3000);
  const QVariantList logs = LogService::instance().fetchLogs(filter);
  const QString msg = logs.first().toMap().value("message").toString();
  QVERIFY2(msg.contains("LUFS") && !msg.contains("dBFS"), qPrintable(msg));

  ctrl.setDeckLevelMatchDb("B", 0.0);
}

void TestWorkspaceV381::
    testPeq16BandsHpfLpfQMasterDspPresetAndPlaybackHistory() {
  EngineController &ctrl = EngineController::instance();
  QVERIFY(ctrl.initialize(true));

  // 1. 16-Band PEQ per channel (index 15 accessible & preserved)
  QCOMPARE(ParametricEQ::BANDS_PER_CHANNEL, size_t(16));
  ctrl.setPeqBand(false, 15, 17500.0, -3.5, 2.2, 2 /*HighShelf*/, true);
  ctrl.setPeqBand(true, 14, 13000.0, 2.5, 1.5, 0 /*Peak*/, true);
  ctrl.setPeqBypassed(false);

  // 2. Variable HPF Q & LPF Q [0.1, 10.0]
  ctrl.setFilterParams(120.0, true, 1, 8000.0, true, 0, 3.5, 0.3);
  ctrl.setDspNodeBypass("Filter", false);
  const QVariantMap fltMap = ctrl.getFilterParams();
  QVERIFY(std::abs(fltMap.value("hpfQ").toDouble() - 3.5) < 1e-4);
  QVERIFY(std::abs(fltMap.value("lpfQ").toDouble() - 0.3) < 1e-4);

  // 3. Configure other nodes & save full 6-node master_dsp preset
  ctrl.setGeqBandGain(0, -4.0);
  ctrl.setGeqBandGain(31, 3.0);
  ctrl.setGeqBypassed(false);
  ctrl.setCompressorParams(-18.0, 4.5, 5.0, 80.0, 2.5, 4.0);
  ctrl.setDspNodeBypass("Compressor", false);
  ctrl.setLimiterParams(-1.2, 40.0, 1.5);
  ctrl.setDspNodeBypass("Limiter", false);
  ctrl.setReverbParams(0.65, 0.4, 0.25, 12.0, true);
  ctrl.setDspNodeBypass("Reverb", false);

  const QVariantMap captured = ctrl.captureCurrentStateAsPreset("master_dsp");
  QVERIFY(ctrl.savePreset("master_dsp", "test_full_master", captured));

  // Scrambling all parameters & bypassing all nodes
  ctrl.setPeqBand(false, 15, 1000.0, 0.0, 1.0, 0, false);
  ctrl.setGeqBandGain(0, 0.0);
  ctrl.setFilterParams(20.0, false, 0, 20000.0, false, 0, 0.707, 0.707);
  ctrl.setPeqBypassed(true);
  ctrl.setGeqBypassed(true);
  ctrl.setDspNodeBypass("Filter", true);
  ctrl.setDspNodeBypass("Compressor", true);
  ctrl.setDspNodeBypass("Limiter", true);
  ctrl.setDspNodeBypass("Reverb", true);

  // Apply saved 6-node preset -> all nodes & Q & band 15 restored
  QVERIFY(ctrl.applyPresetProfile("master_dsp", "test_full_master"));
  QCOMPARE(ctrl.isPeqBypassed(), false);
  QCOMPARE(ctrl.isGeqBypassed(), false);
  QCOMPARE(ctrl.isDspNodeBypassed("Filter"), false);
  QCOMPARE(ctrl.isDspNodeBypassed("Compressor"), false);
  QCOMPARE(ctrl.isDspNodeBypassed("Limiter"), false);
  QCOMPARE(ctrl.isDspNodeBypassed("Reverb"), false);
  QCOMPARE(ctrl.getGeqBandGain(0), -4.0);
  QCOMPARE(ctrl.getGeqBandGain(31), 3.0);
  QCOMPARE(ctrl.getPeqBand(false, 15).value("gainDb").toDouble(), -3.5);
  QCOMPARE(ctrl.getPeqBand(true, 14).value("gainDb").toDouble(), 2.5);
  QVERIFY(std::abs(ctrl.getFilterParams().value("hpfQ").toDouble() - 3.5) <
          1e-4);
  QVERIFY(std::abs(ctrl.getFilterParams().value("lpfQ").toDouble() - 0.3) <
          1e-4);
  QCOMPARE(ctrl.getCompressorParams().value("thresholdDb").toDouble(), -18.0);
  QCOMPARE(ctrl.getLimiterParams().value("ceilingDb").toDouble(), -1.2);
  QCOMPARE(ctrl.getReverbParams().value("roomSize").toDouble(), 0.65);

  // 4. Playback history extraction from SQLite log
  const QString histWav = m_tempDir->filePath("history_check.wav");
  QVERIFY(createTestWav(histWav, 48000.0, 2400));
  QVERIFY(ctrl.loadTrack("A", histWav));
  ctrl.play("A");
  ctrl.stop("A");
  LogService::instance().flush();

  const QVariantList history = LogService::instance().fetchPlaybackHistory(50);
  QVERIFY(!history.isEmpty());
  bool foundHist = false;
  for (const auto &item : history) {
    const QVariantMap row = item.toMap();
    if (row.value("fileName").toString() == "history_check.wav") {
      foundHist = true;
      QCOMPARE(row.value("deck").toString(), QString("A"));
      break;
    }
  }
  QVERIFY(foundHist);
}

void TestWorkspaceV381::
    testPhase4GapFixesRenameRollbackExternalReloadTargetedStopHardlink() {
  auto &ws = WorkspaceManager::instance();
  auto &ctrl = desk32::core::EngineController::instance();
  QVERIFY(ctrl.initialize(true));

  const QString wsDir = m_tempDir->filePath("ws_gap_fixes");
  QDir().mkpath(wsDir);
  QString err;
  QVERIFY2(ws.registerAndOpenWorkspace(wsDir, err), qPrintable(err));

  const QString extSrc1 = m_tempDir->filePath("track_one.wav");
  const QString extSrc2 = m_tempDir->filePath("track_two.wav");
  QVERIFY(createTestWav(extSrc1, 48000.0, 24000));
  QVERIFY(createTestWav(extSrc2, 48000.0, 24000));

  QCOMPARE(ws.importFile(extSrc1).status, ImportResultStatus::Imported);
  QCOMPARE(ws.importFile(extSrc2).status, ImportResultStatus::Imported);

  // Item 25: adoptSave rollback succeeds even after renameWorkspaceFile +
  // moveWorkspaceFile
  QString baseSaveId;
  QVERIFY2(ws.createSave("Baseline before rename/move", baseSaveId, err),
           qPrintable(err));
  QVERIFY2(ws.renameWorkspaceFile("track_one.wav", "renamed_one.wav", err),
           qPrintable(err));
  QVERIFY2(ws.moveWorkspaceFile("renamed_one.wav", "Disc1", err),
           qPrintable(err));
  QVERIFY(QFile::exists(wsDir + "/Disc1/renamed_one.wav"));
  QVERIFY(!QFile::exists(wsDir + "/track_one.wav"));

  const RollbackResult rb = ws.adoptSave(baseSaveId);
  QVERIFY2(rb.success, qPrintable(rb.errorMessage));
  QVERIFY(QFile::exists(wsDir + "/track_one.wav"));
  QVERIFY(!QFile::exists(wsDir + "/Disc1/renamed_one.wav"));

  // Item 26: External modification persists externallyModified badge +
  // refreshes Deck metadata
  QVERIFY(ctrl.loadTrack("A", wsDir + "/track_one.wav"));
  {
    TrackMetadata extMeta;
    extMeta.title = "Externally Edited Title";
    extMeta.artist = "External Artist";
    std::string tagErr;
    QVERIFY(MetadataReader::writeUserTags(
                (wsDir + "/track_one.wav").toStdString(), extMeta, tagErr) ==
            TagWriteStatus::Success);
  }
  const QStringList modMsgs = ws.verifyWorkspaceIntegrity();
  QVERIFY(!modMsgs.isEmpty());
  // Badge persists across verifyWorkspaceIntegrity -> listWorkspaceFiles!
  const auto entriesAfterVerify = ws.listWorkspaceFiles();
  bool flagged = false;
  for (const auto &e : entriesAfterVerify) {
    if (e.relativePath == "track_one.wav") {
      flagged = e.externallyModified;
    }
  }
  QVERIFY(flagged);
  const auto metaPtr = ctrl.deckManager()->deck('A')->metadata();
  QVERIFY(metaPtr != nullptr);
  QCOMPARE(QString::fromStdString(metaPtr->title),
           QString("Externally Edited Title"));

  ws.acknowledgeExternalModifications();
  for (const auto &e : ws.listWorkspaceFiles()) {
    if (e.relativePath == "track_one.wav") {
      QVERIFY(!e.externallyModified);
    }
  }

  // Item 27: Targeted playback stop only stops the deck holding the modified
  // file
  QVERIFY(ctrl.loadTrack("A", wsDir + "/track_one.wav"));
  QVERIFY(ctrl.loadTrack("B", wsDir + "/track_two.wav"));
  ctrl.play("A");
  QCOMPARE(ctrl.deckManager()->deck('A')->state(),
           desk32::engine::deck::TransportState::Playing);
  ctrl.play("B");
  QCOMPARE(ctrl.deckManager()->deck('A')->state(),
           desk32::engine::deck::TransportState::Paused);
  QCOMPARE(ctrl.deckManager()->deck('B')->state(),
           desk32::engine::deck::TransportState::Playing);

  QVERIFY2(ws.renameWorkspaceFile("track_one.wav", "renamed_targeted.wav", err),
           qPrintable(err));
  QCOMPARE(ctrl.deckManager()->deck('A')->state(),
           desk32::engine::deck::TransportState::Stopped);
  QCOMPARE(ctrl.deckManager()->deck('B')->state(),
           desk32::engine::deck::TransportState::Playing);
  ctrl.stop("B");

  // Item 28: Hard-link rejection on rename, move, and delete
  const QString hlTarget = wsDir + "/hardlink_target.wav";
  QVERIFY(::link((wsDir + "/track_two.wav").toUtf8().constData(),
                 hlTarget.toUtf8().constData()) == 0);
  ws.refreshIndexAfterInternalWrite();
  QString hlErr;
  QVERIFY(
      !ws.renameWorkspaceFile("hardlink_target.wav", "hl_renamed.wav", hlErr));
  QVERIFY(!ws.moveWorkspaceFile("hardlink_target.wav", "Sub", hlErr));
  QVERIFY(!ws.deleteWorkspaceFile("hardlink_target.wav", hlErr));
  ::unlink(hlTarget.toUtf8().constData());
}

void TestWorkspaceV381::
    testWorkspaceAuditStereoOnlySelfCopyExternalAddAndLogOnlyIndex() {
  auto &ws = WorkspaceManager::instance();
  auto &ctrl = desk32::core::EngineController::instance();
  QVERIFY(ctrl.initialize(true));

  const QString wsDir = m_tempDir->filePath("ws_audit_edge_cases");
  const QString srcDir = m_tempDir->filePath("src_audit_edge_cases");
  QDir().mkpath(wsDir);
  QDir().mkpath(srcDir);

  QString err;
  QVERIFY2(ws.registerAndOpenWorkspace(wsDir, err), qPrintable(err));

  // Create a clean 2ch stereo source WAV first
  const QString stereoWav = srcDir + "/stereo.wav";
  QVERIFY(createTestWav(stereoWav, 48000.0, 2400));

  // 1. AUD-10: Reject mono (1ch) and multichannel audio during importFile()
  const QString monoWav = srcDir + "/mono.wav";
  {
    QProcess ff;
    ff.start(QStringLiteral("ffmpeg"),
             {QStringLiteral("-y"), QStringLiteral("-v"),
              QStringLiteral("quiet"), QStringLiteral("-i"), stereoWav,
              QStringLiteral("-ac"), QStringLiteral("1"), monoWav});
    QVERIFY(ff.waitForFinished(10000) && ff.exitCode() == 0 &&
            QFile::exists(monoWav));
  }
  const auto monoRes = ws.importFile(monoWav);
  QCOMPARE(monoRes.status, ImportResultStatus::Failed);
  QVERIFY(monoRes.message.contains("Non-stereo") ||
          monoRes.message.contains("AUD-10"));

  // 2. Self-copy guard & getDeckState() canCopyToWorkspace /
  // isInsideOpenWorkspace
  const auto stereoImp = ws.importFile(stereoWav);
  QCOMPARE(stereoImp.status, ImportResultStatus::Imported);

  const auto selfCopyRes = ws.importFile(stereoImp.destPath);
  QCOMPARE(selfCopyRes.status, ImportResultStatus::Failed);
  QVERIFY(selfCopyRes.message.contains("already inside the open workspace"));

  QVERIFY(ctrl.loadTrack("A", stereoImp.destPath));
  const QVariantMap wsDeckState = ctrl.getDeckState("A");
  QCOMPARE(wsDeckState["isInsideOpenWorkspace"].toBool(), true);
  QCOMPARE(wsDeckState["canCopyToWorkspace"].toBool(), false);
  QCOMPARE(wsDeckState["trackOrigin"].toInt(),
           static_cast<int>(TrackOrigin::WorkspaceAppCopied));
  QVERIFY(!ctrl.copyDeckTrackToWorkspace("A"));

  QVERIFY(ctrl.loadTrack("B", stereoWav));
  const QVariantMap extDeckState = ctrl.getDeckState("B");
  QCOMPARE(extDeckState["isInsideOpenWorkspace"].toBool(), false);
  QCOMPARE(extDeckState["canCopyToWorkspace"].toBool(), true);
  QCOMPARE(extDeckState["trackOrigin"].toInt(),
           static_cast<int>(TrackOrigin::OutsideWorkspace));
  ctrl.stop("A");
  ctrl.stop("B");

  // 3. External file addition detection against state_index.json & TrackOrigin::WorkspaceExternal
  const QString intruderPath = wsDir + "/externally_dropped.wav";
  QVERIFY(createTestWav(intruderPath, 48000.0, 2400));
  const QStringList extChanges = ws.verifyWorkspaceIntegrity();
  bool sawExternalAdd = false;
  for (const QString &m : extChanges) {
    if (m.contains("externally_dropped.wav") &&
        m.contains("Externally added")) {
      sawExternalAdd = true;
    }
  }
  QVERIFY(sawExternalAdd);

  QVERIFY(ctrl.loadTrack("C", intruderPath));
  QCOMPARE(ctrl.getDeckState("C")["trackOrigin"].toInt(),
           static_cast<int>(TrackOrigin::WorkspaceExternal));
  QCOMPARE(ws.getFileDetails("externally_dropped.wav")["trackOrigin"].toInt(),
           static_cast<int>(TrackOrigin::WorkspaceExternal));
  ctrl.stop("C");

  ws.acknowledgeExternalModifications();
  QVERIFY(ws.deleteWorkspaceFile("externally_dropped.wav", err));

  // 4. AAC codec rejection (2026-12-01 policy: reject AAC in all containers
  // including .m4a & .aac with Error 1006, while preserving ALAC .m4a support)
  const QString adtsAac = srcDir + "/raw_stereo.aac";
  const QString aacM4a = srcDir + "/aac_in_m4a.m4a";
  const QString alacM4a = srcDir + "/alac_in_m4a.m4a";
  {
    QProcess ff;
    ff.start(QStringLiteral("ffmpeg"),
             {QStringLiteral("-y"), QStringLiteral("-v"),
              QStringLiteral("quiet"), QStringLiteral("-i"), stereoWav,
              QStringLiteral("-c:a"), QStringLiteral("aac"),
              QStringLiteral("-f"), QStringLiteral("adts"), adtsAac});
    QVERIFY(ff.waitForFinished(10000) && ff.exitCode() == 0 &&
            QFile::exists(adtsAac));
  }
  {
    QProcess ff;
    ff.start(QStringLiteral("ffmpeg"),
             {QStringLiteral("-y"), QStringLiteral("-v"),
              QStringLiteral("quiet"), QStringLiteral("-i"), stereoWav,
              QStringLiteral("-c:a"), QStringLiteral("aac"), aacM4a});
    QVERIFY(ff.waitForFinished(10000) && ff.exitCode() == 0 &&
            QFile::exists(aacM4a));
  }
  {
    QProcess ff;
    ff.start(QStringLiteral("ffmpeg"),
             {QStringLiteral("-y"), QStringLiteral("-v"),
              QStringLiteral("quiet"), QStringLiteral("-i"), stereoWav,
              QStringLiteral("-c:a"), QStringLiteral("alac"), alacM4a});
    QVERIFY(ff.waitForFinished(10000) && ff.exitCode() == 0 &&
            QFile::exists(alacM4a));
  }

  // Importing genuine .aac / .wma / .dsf in single-file importFile() hits decoder codec
  // policy (1006 / 1007 / 1008); non-audio (.txt) and unreadable 4-byte dummy stubs
  // hit Error 7016; corrupt .wav hits decoder probe Error 1001.
  const auto aacImp = ws.importFile(adtsAac);
  QCOMPARE(aacImp.status, ImportResultStatus::Failed);
  QVERIFY(aacImp.message.contains(QString::number(ErrorCode::TrackAacCodecRejected)));
  QVERIFY(aacImp.message.contains("AAC", Qt::CaseInsensitive));
  QVERIFY(!QFile::exists(wsDir + "/raw_stereo.aac"));

  const QString stereoWma = srcDir + "/stereo_track.wma";
  {
    QProcess ff;
    ff.start(QStringLiteral("ffmpeg"),
             {QStringLiteral("-y"), QStringLiteral("-v"),
              QStringLiteral("quiet"), QStringLiteral("-i"), stereoWav,
              QStringLiteral("-c:a"), QStringLiteral("wmav2"), stereoWma});
    QVERIFY(ff.waitForFinished(10000) && ff.exitCode() == 0 &&
            QFile::exists(stereoWma));
  }
  const QString realDsf = srcDir + "/real_dsd64.dsf";
  {
    constexpr uint32_t kBlockSize = 4096;
    constexpr uint64_t kDataBytes = kBlockSize * 2ULL;
    constexpr uint64_t kTotalSize = 28ULL + 52ULL + 12ULL + kDataBytes;
    QByteArray buf;
    auto appendU32 = [&](uint32_t v) {
      for (int i = 0; i < 4; ++i) buf.append(static_cast<char>((v >> (8 * i)) & 0xFF));
    };
    auto appendU64 = [&](uint64_t v) {
      for (int i = 0; i < 8; ++i) buf.append(static_cast<char>((v >> (8 * i)) & 0xFF));
    };
    buf.append("DSD ", 4);
    appendU64(28);
    appendU64(kTotalSize);
    appendU64(0);
    buf.append("fmt ", 4);
    appendU64(52);
    appendU32(1);
    appendU32(0);
    appendU32(2);
    appendU32(2);
    appendU32(2822400);
    appendU32(1);
    appendU64(static_cast<uint64_t>(kBlockSize) * 8ULL);
    appendU32(kBlockSize);
    appendU32(0);
    buf.append("data", 4);
    appendU64(12ULL + kDataBytes);
    buf.append(static_cast<int>(kDataBytes), static_cast<char>(0x55));
    QFile f(realDsf);
    QVERIFY(f.open(QIODevice::WriteOnly));
    QCOMPARE(f.write(buf), buf.size());
  }
  const QString spoofWmaWav = srcDir + "/spoofed_wma.wav";
  const QString spoofDsdM4a = srcDir + "/spoofed_dsd.m4a";
  QVERIFY(QFile::copy(stereoWma, spoofWmaWav));
  QVERIFY(QFile::copy(realDsf, spoofDsdM4a));

  const auto wmaImp = ws.importFile(stereoWma);
  QCOMPARE(wmaImp.status, ImportResultStatus::Failed);
  QVERIFY(wmaImp.message.contains(QString::number(ErrorCode::TrackWmaCodecRejected)));
  QVERIFY(wmaImp.message.contains("WMA", Qt::CaseInsensitive));
  QVERIFY(wmaImp.message.contains("licensing policy", Qt::CaseInsensitive));
  QVERIFY(!QFile::exists(wsDir + "/stereo_track.wma"));

  const auto spoofWmaImp = ws.importFile(spoofWmaWav);
  QCOMPARE(spoofWmaImp.status, ImportResultStatus::Failed);
  QVERIFY(spoofWmaImp.message.contains(QString::number(ErrorCode::TrackWmaCodecRejected)));
  QVERIFY(!QFile::exists(wsDir + "/spoofed_wma.wav"));

  const auto dsfImp = ws.importFile(realDsf);
  QCOMPARE(dsfImp.status, ImportResultStatus::Failed);
  QVERIFY(dsfImp.message.contains(QString::number(ErrorCode::TrackDsdCodecRejected)));
  QVERIFY(dsfImp.message.contains("DSD", Qt::CaseInsensitive));
  QVERIFY(!dsfImp.message.contains("licensing policy", Qt::CaseInsensitive));
  QVERIFY(!QFile::exists(wsDir + "/real_dsd64.dsf"));

  const auto spoofDsdImp = ws.importFile(spoofDsdM4a);
  QCOMPARE(spoofDsdImp.status, ImportResultStatus::Failed);
  QVERIFY(spoofDsdImp.message.contains(QString::number(ErrorCode::TrackDsdCodecRejected)));
  QVERIFY(!QFile::exists(wsDir + "/spoofed_dsd.m4a"));

  const QString notesTxt = srcDir + "/notes.txt";
  {
    QFile f(notesTxt);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("NOT_AUDIO");
  }
  const QString dummyDff = srcDir + "/sample.dff";
  {
    QFile f(dummyDff);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("FRM8");
  }
  const QString corruptWav = srcDir + "/corrupt_audio.wav";
  {
    QFile f(corruptWav);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("NOT_A_VALID_WAV_STREAM");
  }

  for (const QString &unsupPath : {notesTxt, dummyDff}) {
    const auto uRes = ws.importFile(unsupPath);
    QCOMPARE(uRes.status, ImportResultStatus::Failed);
    QVERIFY(uRes.message.contains(QString::number(ErrorCode::WorkspaceImportExcludedUnsupported)));
    QVERIFY(!QFile::exists(wsDir + "/" + QFileInfo(unsupPath).fileName()));
  }

  const auto corruptRes = ws.importFile(corruptWav);
  QCOMPARE(corruptRes.status, ImportResultStatus::Failed);
  QVERIFY(corruptRes.message.contains(QString::number(ErrorCode::TrackOpenFailed)));
  QVERIFY(!QFile::exists(wsDir + "/corrupt_audio.wav"));

  const auto aacM4aImp = ws.importFile(aacM4a);
  QCOMPARE(aacM4aImp.status, ImportResultStatus::Failed);
  QVERIFY(aacM4aImp.message.contains("AAC", Qt::CaseInsensitive));
  QVERIFY(aacM4aImp.message.contains(QString::number(ErrorCode::TrackAacCodecRejected)));

  // Extension/content mismatch with playable audio behind a known unsupported extension
  // (.wma/.dsf) must fail after probe with Error 7016 and reason=extension_content_mismatch
  // (never reaching TagLib provenance embedding), whereas AAC content with .wma must still
  // fail at the probe stage with Error 1006.
  const QString wavAsWma = srcDir + "/wav_as_wma.wma";
  const QString wavAsDsf = srcDir + "/wav_as_dsf.dsf";
  const QString aacAsWma = srcDir + "/aac_as_wma.wma";
  QVERIFY(QFile::copy(stereoWav, wavAsWma));
  QVERIFY(QFile::copy(stereoWav, wavAsDsf));
  QVERIFY(QFile::copy(aacM4a, aacAsWma));

  const auto wavAsWmaImp = ws.importFile(wavAsWma);
  QCOMPARE(wavAsWmaImp.status, ImportResultStatus::Failed);
  QCOMPARE(wavAsWmaImp.message,
           QStringLiteral(
               "Cannot import 'wav_as_wma.wma': the file contains WAV audio "
               "but uses the unsupported '.wma' extension. Rename the file to "
               "match its actual format (Error 7016)."));
  QVERIFY(!QFile::exists(wsDir + "/wav_as_wma.wma"));

  const auto wavAsDsfImp = ws.importFile(wavAsDsf);
  QCOMPARE(wavAsDsfImp.status, ImportResultStatus::Failed);
  QCOMPARE(wavAsDsfImp.message,
           QStringLiteral(
               "Cannot import 'wav_as_dsf.dsf': the file contains WAV audio "
               "but uses the unsupported '.dsf' extension. Rename the file to "
               "match its actual format (Error 7016)."));
  QVERIFY(!QFile::exists(wsDir + "/wav_as_dsf.dsf"));

  const auto aacAsWmaImp = ws.importFile(aacAsWma);
  QCOMPARE(aacAsWmaImp.status, ImportResultStatus::Failed);
  QVERIFY(aacAsWmaImp.message.contains("AAC", Qt::CaseInsensitive));
  QVERIFY(aacAsWmaImp.message.contains(QString::number(ErrorCode::TrackAacCodecRejected)));
  QVERIFY(!aacAsWmaImp.message.contains(QString::number(ErrorCode::WorkspaceImportExcludedUnsupported)));
  QVERIFY(!QFile::exists(wsDir + "/aac_as_wma.wma"));

  // Externally placed AAC/WMA/DSD files inside workspace must still be rejected by Deck load
  const QString extAacM4a = wsDir + "/external_aac.m4a";
  const QString extWma = wsDir + "/external_wma.wma";
  const QString extDsf = wsDir + "/external_dsd.dsf";
  QVERIFY(QFile::copy(aacM4a, extAacM4a));
  QVERIFY(QFile::copy(stereoWma, extWma));
  QVERIFY(QFile::copy(realDsf, extDsf));
  QVERIFY(!ws.verifyWorkspaceIntegrity().isEmpty());
  QVERIFY(!ctrl.loadTrack("D", extAacM4a));
  QCOMPARE(ctrl.lastTrackLoadErrorCode(), ErrorCode::TrackAacCodecRejected);
  QVERIFY(ctrl.lastTrackLoadError().contains("AAC", Qt::CaseInsensitive));
  QVERIFY(!ctrl.loadTrack("D", extWma));
  QCOMPARE(ctrl.lastTrackLoadErrorCode(), ErrorCode::TrackWmaCodecRejected);
  QVERIFY(ctrl.lastTrackLoadError().contains("WMA", Qt::CaseInsensitive));
  QVERIFY(!ctrl.loadTrack("D", extDsf));
  QCOMPARE(ctrl.lastTrackLoadErrorCode(), ErrorCode::TrackDsdCodecRejected);
  QVERIFY(ctrl.lastTrackLoadError().contains("DSD", Qt::CaseInsensitive));
  QVERIFY(ws.deleteWorkspaceFile("external_aac.m4a", err));
  QVERIFY(ws.deleteWorkspaceFile("external_wma.wma", err));
  QVERIFY(ws.deleteWorkspaceFile("external_dsd.dsf", err));

  // ALAC in .m4a and FLAC must import and load normally
  const auto alacImp = ws.importFile(alacM4a);
  QCOMPARE(alacImp.status, ImportResultStatus::Imported);
  QVERIFY(ctrl.loadTrack("D", alacImp.destPath));
  ctrl.stop("D");

  const QString stereoFlac = srcDir + "/stereo_track.flac";
  QVERIFY(createTestFlacViaFfmpeg(stereoWav, stereoFlac));
  const auto flacImp = ws.importFile(stereoFlac);
  QCOMPARE(flacImp.status, ImportResultStatus::Imported);
  QVERIFY(ctrl.loadTrack("D", flacImp.destPath));
  ctrl.stop("D");

  // Verify AAC (1006), WMA (1007), DSD (1008), unsupported extension gate (7016),
  // extension/content mismatch (7016), and corrupt decode probe (1001) rejections were logged
  LogService::instance().flush();
  {
    desk32::core::log::LogFilter f;
    f.limit = 200;
    const auto evs = LogService::instance().queryLogs(f);
    bool foundWsAac = false;
    bool foundWsAacSpoofWma = false;
    bool foundWsAacSpoofWmaMismatch = false;
    bool foundDeckAac = false;
    bool foundWsWma = false;
    bool foundDeckWma = false;
    bool foundWsDsd = false;
    bool foundDeckDsd = false;
    bool foundWsTxtGate = false;
    bool foundWsWavAsWmaMismatch = false;
    bool foundWsWavAsDsfMismatch = false;
    bool foundWsCorruptProbe = false;
    for (const auto &ev : evs) {
      if (ev.errorCode == ErrorCode::TrackAacCodecRejected) {
        if (ev.category == "Workspace" && ev.operation == "ImportFile") {
          foundWsAac = true;
          if (ev.target.find("aac_as_wma.wma") != std::string::npos) {
            const QJsonObject det = QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson)).object();
            if (det.value("reason").toString() == "aac_codec_rejected") {
              foundWsAacSpoofWma = true;
            }
          }
        }
        if (ev.category == "Deck" && ev.operation == "LoadTrack") {
          foundDeckAac = true;
        }
      }
      if (ev.errorCode == ErrorCode::TrackWmaCodecRejected) {
        const QJsonObject det = QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson)).object();
        if (det.value("reason").toString() == "wma_codec_rejected") {
          if (ev.category == "Workspace" && ev.operation == "ImportFile") {
            foundWsWma = true;
          }
          if (ev.category == "Deck" && ev.operation == "LoadTrack") {
            foundDeckWma = true;
          }
        }
      }
      if (ev.errorCode == ErrorCode::TrackDsdCodecRejected) {
        const QJsonObject det = QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson)).object();
        if (det.value("reason").toString() == "dsd_codec_rejected") {
          if (ev.category == "Workspace" && ev.operation == "ImportFile") {
            foundWsDsd = true;
          }
          if (ev.category == "Deck" && ev.operation == "LoadTrack") {
            foundDeckDsd = true;
          }
        }
      }
      if (ev.category == "Workspace" && ev.operation == "ImportFile" &&
          ev.status == "Failed") {
        if (ev.errorCode == ErrorCode::WorkspaceImportExcludedUnsupported &&
            ev.target.find("notes.txt") != std::string::npos) {
          const QJsonObject det = QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson)).object();
          if (det.value("reason").toString() == "unsupported_format") {
            foundWsTxtGate = true;
          }
        }
        if (ev.errorCode == ErrorCode::WorkspaceImportExcludedUnsupported &&
            ev.target.find("wav_as_wma.wma") != std::string::npos) {
          const QJsonObject det = QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson)).object();
          if (det.value("reason").toString() == "extension_content_mismatch" &&
              det.value("extension").toString() == "wma" &&
              det.value("detected_codec").toString() == "pcm_s24le" &&
              det.value("source_path").toString() == QFileInfo(wavAsWma).canonicalFilePath()) {
            foundWsWavAsWmaMismatch = true;
          }
        }
        if (ev.errorCode == ErrorCode::WorkspaceImportExcludedUnsupported &&
            ev.target.find("wav_as_dsf.dsf") != std::string::npos) {
          const QJsonObject det = QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson)).object();
          if (det.value("reason").toString() == "extension_content_mismatch" &&
              det.value("extension").toString() == "dsf" &&
              det.value("detected_codec").toString() == "pcm_s24le" &&
              det.value("source_path").toString() == QFileInfo(wavAsDsf).canonicalFilePath()) {
            foundWsWavAsDsfMismatch = true;
          }
        }
        if (ev.target.find("aac_as_wma.wma") != std::string::npos &&
            ev.errorCode == ErrorCode::WorkspaceImportExcludedUnsupported) {
          foundWsAacSpoofWmaMismatch = true;
        }
        if (ev.errorCode == ErrorCode::TrackOpenFailed &&
            ev.target.find("corrupt_audio.wav") != std::string::npos) {
          const QJsonObject det = QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson)).object();
          if (det.value("reason").toString() == "decoder_open_failed" &&
              !det.value("decoder_error").toString().isEmpty()) {
            foundWsCorruptProbe = true;
          }
        }
      }
    }
    QVERIFY(foundWsAac);
    QVERIFY(foundWsAacSpoofWma);
    QVERIFY(!foundWsAacSpoofWmaMismatch);
    QVERIFY(foundDeckAac);
    QVERIFY(foundWsWma);
    QVERIFY(foundDeckWma);
    QVERIFY(foundWsDsd);
    QVERIFY(foundDeckDsd);
    QVERIFY(foundWsTxtGate);
    QVERIFY(foundWsWavAsWmaMismatch);
    QVERIFY(foundWsWavAsDsfMismatch);
    QVERIFY(foundWsCorruptProbe);
  }

  // Also verify externally copying a provenance-tagged file from outside still detects externally_added -> WorkspaceExternal
  const QString spoofedCopy = wsDir + "/externally_copied_tagged.wav";
  QVERIFY(QFile::copy(stereoImp.destPath, spoofedCopy));
  QVERIFY(!ws.verifyWorkspaceIntegrity().isEmpty());
  QCOMPARE(ws.getFileDetails("externally_copied_tagged.wav")["trackOrigin"].toInt(),
           static_cast<int>(TrackOrigin::WorkspaceExternal));
  QVERIFY(ws.deleteWorkspaceFile("externally_copied_tagged.wav", err));
}

void TestWorkspaceV381::testUnregisterWorkspaceLifecycle() {
  auto &ws = WorkspaceManager::instance();
  const QString wsA = m_tempDir->filePath("ws_unreg_a");
  const QString wsB = m_tempDir->filePath("ws_unreg_b");
  const QString wsMissing = m_tempDir->filePath("ws_unreg_missing");
  QDir().mkpath(wsA);
  QDir().mkpath(wsB);
  QDir().mkpath(wsMissing);

  const QString trackA = wsA + "/keep_me.wav";
  QVERIFY(createTestWav(trackA, 48000.0, 24000));

  QString err;
  QVERIFY(ws.registerAndOpenWorkspace(wsA, err));
  QVERIFY(ws.registerWorkspace(wsB, err));
  QVERIFY(ws.registerWorkspace(wsMissing, err));
  QCOMPARE(ws.getRegisteredWorkspaces().size(), 3);

  // 1. Unregister closed/locked workspace B -> removed from registry, directory
  // stays on disk
  QVERIFY(ws.unregisterWorkspaceFromUi(wsB));
  QVERIFY(QDir(wsB).exists());
  QCOMPARE(ws.getRegisteredWorkspaces().size(), 2);

  // 2. Unregister already-deleted directory from disk -> still succeeds via
  // normalized path match
  QDir(wsMissing).removeRecursively();
  QVERIFY(!QDir(wsMissing).exists());
  QVERIFY(ws.unregisterWorkspaceFromUi(wsMissing));
  QCOMPARE(ws.getRegisteredWorkspaces().size(), 1);

  // 3. Re-unregistering non-registered path returns false cleanly
  QVERIFY(!ws.unregisterWorkspace(wsB, err));
  QVERIFY(!err.isEmpty());

  // 4. Unregistering currently open workspace A closes/unlocks it into
  // Read-Only mode, keeps files on disk
  QVERIFY(ws.hasOpenWorkspace());
  QVERIFY(ws.unregisterWorkspaceFromUi(wsA));
  QVERIFY(!ws.hasOpenWorkspace());
  QVERIFY(ws.isReadOnlyMode());
  QCOMPARE(ws.getRegisteredWorkspaces().size(), 0);
  QVERIFY(QFile::exists(trackA));
}

void TestWorkspaceV381::testMissingOpenWorkspaceRootFailSafe() {
  auto &ws = WorkspaceManager::instance();
  EngineController &ctrl = EngineController::instance();
  QVERIFY(ctrl.initialize(true));

  const QString wsRoot = m_tempDir->filePath("ws_vanished");
  const QString extWav = m_tempDir->filePath("ext_src.wav");
  QDir().mkpath(wsRoot);
  QVERIFY(createTestWav(extWav, 48000.0, 48000));

  QString err;
  QVERIFY(ws.registerAndOpenWorkspace(wsRoot, err));
  QVERIFY(ws.hasOpenWorkspace());

  const auto imp = ws.importFile(extWav);
  QCOMPARE(imp.status, ImportResultStatus::Imported);
  QVERIFY(ctrl.loadWorkspaceTrack("A", imp.destPath));
  ctrl.play("A");
  QCOMPARE(ctrl.deckManager()->deck('A')->state(),
           desk32::engine::deck::TransportState::Playing);
  // Allow queued QFileSystemWatcher::addPaths() setup to settle before external
  // deletion
  QCoreApplication::processEvents();

  QString receivedOp;
  QString receivedMsg;
  auto conn = connect(&ws, &WorkspaceManager::workspaceErrorOccurred, this,
                      [&](const QString &op, const QString &msg) {
                        receivedOp = op;
                        receivedMsg = msg;
                      });

  // Externally delete the entire open workspace root folder on disk
  QVERIFY(QDir(wsRoot).removeRecursively());
  QVERIFY(!QDir(wsRoot).exists());

  // QFileSystemWatcher on parent/root detects disappearance and engages
  // fail-safe automatically
  QTRY_VERIFY_WITH_TIMEOUT(!ws.hasOpenWorkspace(), 3000);
  disconnect(conn);

  QVERIFY(ws.isReadOnlyMode());
  QVERIFY(ws.isSelectionFinalized());
  QVERIFY(!ws.canOpenWorkspaceInSession());
  QVERIFY(ws.openWorkspacePath().isEmpty());
  QCOMPARE(receivedOp, QStringLiteral("WorkspaceRootMissing"));
  QVERIFY(receivedMsg.contains(wsRoot));
  QCOMPARE(ctrl.deckManager()->deck('A')->state(),
           desk32::engine::deck::TransportState::Stopped);

  // LogService records RootMissingFailSafe Failed
  QVariantMap filter;
  filter["category"] = QStringLiteral("Workspace");
  filter["operation"] = QStringLiteral("RootMissingFailSafe");
  QTRY_VERIFY_WITH_TIMEOUT(!LogService::instance().fetchLogs(filter).isEmpty(),
                           3000);
  const QVariantList logs = LogService::instance().fetchLogs(filter);
  QCOMPARE(logs.first().toMap().value("status").toString(),
           QStringLiteral("Failed"));

  // Clean up registry entry
  QVERIFY(ws.unregisterWorkspaceFromUi(wsRoot));
}

void TestWorkspaceV381::testTrackLoadSymlinkAndNonStereoErrorReporting() {
  auto &ws = WorkspaceManager::instance();
  EngineController &ctrl = EngineController::instance();
  QVERIFY(ctrl.initialize(true));

  const QString srcDir = m_tempDir->filePath("load_err_src");
  const QString wsDir = m_tempDir->filePath("load_err_ws");
  const QString symOnlyDir = m_tempDir->filePath("load_err_sym_only");
  QDir().mkpath(srcDir);
  QDir().mkpath(wsDir);
  QDir().mkpath(symOnlyDir);

  const QString stereoWav = srcDir + "/stereo_ok.wav";
  QVERIFY(createTestWav(stereoWav, 48000.0, 24000));

  const QString monoWav = srcDir + "/mono_bad.wav";
  {
    QProcess ff;
    ff.start(QStringLiteral("ffmpeg"),
             {QStringLiteral("-y"), QStringLiteral("-v"),
              QStringLiteral("quiet"), QStringLiteral("-f"),
              QStringLiteral("lavfi"), QStringLiteral("-i"),
              QStringLiteral("sine=frequency=440:duration=0.2"),
              QStringLiteral("-ar"), QStringLiteral("48000"),
              QStringLiteral("-ac"), QStringLiteral("1"), monoWav});
    QVERIFY(ff.waitForFinished(10000) && ff.exitCode() == 0);
  }

  const QString corruptWav = srcDir + "/corrupt_bad.wav";
  {
    QFile f(corruptWav);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("NOT_A_VALID_AUDIO_FILE_PAYLOAD");
    f.close();
  }

  const QString extSymWav = srcDir + "/ext_symlink.wav";
  QVERIFY(QFile::link(stereoWav, extSymWav));

  // 1. Direct loadTrack on symlink -> rejected with ErrorCode::TrackSymlinkRejected (1004)
  QSignalSpy failSpy(&ctrl, &EngineController::deckLoadFailed);
  QVERIFY(!ctrl.loadTrack("A", extSymWav));
  QCOMPARE(ctrl.lastTrackLoadErrorCode(), ErrorCode::TrackSymlinkRejected);
  QVERIFY(ctrl.lastTrackLoadError().contains(QStringLiteral("symbolic link"),
                                             Qt::CaseInsensitive));
  QVERIFY(ctrl.lastTrackLoadError().contains(QStringLiteral("1004")));
  QCOMPARE(failSpy.count(), 1);
  QCOMPARE(failSpy.takeFirst()[2].toInt(), ErrorCode::TrackSymlinkRejected);

  LogService::instance().flush();
  {
    QVariantMap filter;
    filter["category"] = QStringLiteral("Deck");
    filter["operation"] = QStringLiteral("LoadTrack");
    filter["status"] = QStringLiteral("Failed");
    filter["search"] = QStringLiteral("ext_symlink.wav");
    QTRY_VERIFY_WITH_TIMEOUT(!LogService::instance().fetchLogs(filter).isEmpty(),
                             3000);
    const QVariantMap ev =
        LogService::instance().fetchLogs(filter).first().toMap();
    QCOMPARE(ev.value("errorCode").toInt(), ErrorCode::TrackSymlinkRejected);
    QVERIFY(ev.value("message").toString().contains(QStringLiteral("symbolic link"),
                                                    Qt::CaseInsensitive));
    const QJsonObject det =
        QJsonDocument::fromJson(ev.value("detailsJson").toString().toUtf8())
            .object();
    QCOMPARE(det.value("stage").toString(), QStringLiteral("symlink_check"));
    QCOMPARE(det.value("reason").toString(), QStringLiteral("symlink_rejected"));
    QCOMPARE(det.value("is_symlink").toBool(), true);
    QCOMPARE(det.value("file_exists").toBool(), true);
    QCOMPARE(det.value("symlink_target").toString(), stereoWav);
  }

  // 2. Workspace-internal symlink via loadWorkspaceTrack & loadTrack -> rejected with 1004
  QString err;
  QVERIFY2(ws.registerAndOpenWorkspace(wsDir, err), qPrintable(err));
  const QString wsSymWav = wsDir + "/ws_symlink.wav";
  QVERIFY(QFile::link(stereoWav, wsSymWav));
  QVERIFY(!ctrl.loadWorkspaceTrack("A", "ws_symlink.wav"));
  QCOMPARE(ctrl.lastTrackLoadErrorCode(), ErrorCode::TrackSymlinkRejected);
  QVERIFY(ctrl.lastTrackLoadError().contains(QStringLiteral("symbolic link"),
                                             Qt::CaseInsensitive));
  QCOMPARE(failSpy.count(), 1);
  failSpy.clear();

  // 3. Folder session on symlink folder & symlink-only folder -> rejected with 1004
  const QString symFolder = m_tempDir->filePath("load_err_sym_folder");
  QVERIFY(QFile::link(srcDir, symFolder));
  QVERIFY(!ctrl.startFolderSession("B", symFolder));
  QCOMPARE(ctrl.lastTrackLoadErrorCode(), ErrorCode::TrackSymlinkRejected);
  QCOMPARE(failSpy.count(), 1);
  failSpy.clear();

  const QString symOnlyFile = symOnlyDir + "/01_only_sym.wav";
  QVERIFY(QFile::link(stereoWav, symOnlyFile));
  QVERIFY(!ctrl.startFolderSession("B", symOnlyDir));
  QCOMPARE(ctrl.lastTrackLoadErrorCode(), ErrorCode::TrackSymlinkRejected);
  QCOMPARE(failSpy.count(), 1);
  failSpy.clear();

  // 4. Non-stereo track load -> rejected with ErrorCode::TrackNonStereoRejected (1005)
  QVERIFY(!ctrl.loadTrack("A", monoWav));
  QCOMPARE(ctrl.lastTrackLoadErrorCode(), ErrorCode::TrackNonStereoRejected);
  QVERIFY(ctrl.lastTrackLoadError().contains(QStringLiteral("1005")));
  QCOMPARE(failSpy.count(), 1);
  failSpy.clear();
  LogService::instance().flush();
  {
    QVariantMap filter;
    filter["category"] = QStringLiteral("Deck");
    filter["operation"] = QStringLiteral("LoadTrack");
    filter["status"] = QStringLiteral("Failed");
    filter["search"] = QStringLiteral("mono_bad.wav");
    QTRY_VERIFY_WITH_TIMEOUT(!LogService::instance().fetchLogs(filter).isEmpty(),
                             3000);
    const QVariantMap ev =
        LogService::instance().fetchLogs(filter).first().toMap();
    QCOMPARE(ev.value("errorCode").toInt(), ErrorCode::TrackNonStereoRejected);
    const QJsonObject det =
        QJsonDocument::fromJson(ev.value("detailsJson").toString().toUtf8())
            .object();
    QCOMPARE(det.value("stage").toString(), QStringLiteral("format_check"));
    QCOMPARE(det.value("reason").toString(),
             QStringLiteral("non_stereo_rejected"));
    QCOMPARE(det.value("is_symlink").toBool(), false);
  }

  // 5. Corrupt file load -> stays ErrorCode::TrackOpenFailed (1001), clearly distinct from 1004/1005
  QVERIFY(!ctrl.loadTrack("A", corruptWav));
  QCOMPARE(ctrl.lastTrackLoadErrorCode(), ErrorCode::TrackOpenFailed);
  QCOMPARE(failSpy.count(), 1);
  failSpy.clear();

  // 6. Regular stereo file loads cleanly and clears lastTrackLoadError
  QVERIFY(ctrl.loadTrack("A", stereoWav));
  QCOMPARE(ctrl.lastTrackLoadErrorCode(), 0);
  QVERIFY(ctrl.lastTrackLoadError().isEmpty());

  ctrl.stop("A");
  QVERIFY(ws.unregisterWorkspaceFromUi(wsDir));
}

void TestWorkspaceV381::testTagLibDiagnosticsAggregationCacheAndExtensionGate() {
  auto &ws = WorkspaceManager::instance();
  const QString wsDir = m_tempDir->filePath("ws_taglib_diag");
  const QString srcDir = m_tempDir->filePath("src_taglib_diag");
  QDir().mkpath(wsDir + "/FA");
  QDir().mkpath(wsDir + "/FB");
  QDir().mkpath(wsDir + "/FC");
  QDir().mkpath(srcDir);

  // Create valid 96kHz/24-bit (via ffmpeg FLAC) with metadata tags in FA and FC
  const QString srcWav = srcDir + "/ref.wav";
  QVERIFY(createTestWav(srcWav, 96000.0, 9600, 440.0));
  const QString goodFlacA = wsDir + "/FA/valid_96k.flac";
  const QString goodFlacC = wsDir + "/FC/valid_96k_c.flac";
  {
    QProcess proc;
    proc.start(QStringLiteral("ffmpeg"),
               {QStringLiteral("-y"), QStringLiteral("-v"),
                QStringLiteral("quiet"), QStringLiteral("-i"), srcWav,
                QStringLiteral("-c:a"), QStringLiteral("flac"),
                QStringLiteral("-metadata"), QStringLiteral("title=Valid Track A"),
                QStringLiteral("-metadata"), QStringLiteral("artist=Desk32 QA"),
                goodFlacA});
    QVERIFY(proc.waitForFinished(10000) && proc.exitCode() == 0 &&
            QFile::exists(goodFlacA));
  }
  QVERIFY(QFile::copy(goodFlacA, goodFlacC));

  // Build deterministic 42-byte header-only FLAC (fLaC + non-last STREAMINFO block)
  auto makeBroken42ByteFlac = []() -> QByteArray {
    static constexpr uint8_t kRaw[42] = {
        'f', 'L', 'a', 'C',
        0x00, 0x00, 0x00, 0x22, // isLastBlock=0, type=STREAMINFO(0), length=34
        0x10, 0x00, 0x10, 0x00, // min/max block size = 4096
        0x00, 0x00, 0x00,       // min frame size = 0
        0x00, 0x00, 0x00,       // max frame size = 0
        0x17, 0x70, 0x03, 0x70, // 96000 Hz, 2 ch, 24-bit, upper 4 bits of total samples = 0
        0x00, 0x00, 0x25, 0x80, // total samples = 9600
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    return QByteArray(reinterpret_cast<const char *>(kRaw), sizeof(kRaw));
  };
  const QByteArray broken42Bytes = makeBroken42ByteFlac();
  QCOMPARE(broken42Bytes.size(), 42);
  const QString brokenFlac = wsDir + "/FB/broken_42b.flac";
  {
    QFile bf(brokenFlac);
    QVERIFY(bf.open(QIODevice::WriteOnly));
    QCOMPARE(bf.write(broken42Bytes), qint64(42));
  }

  // Helper to capture STDERR_FILENO and assert zero TagLib output to stderr
  struct StderrCapture {
    int pipeFds[2]{-1, -1};
    int savedFd = -1;
    bool active = false;
    StderrCapture() {
      if (::pipe(pipeFds) == 0) {
        ::fcntl(pipeFds[0], F_SETFL, O_NONBLOCK);
        savedFd = ::dup(STDERR_FILENO);
        if (savedFd >= 0 && ::dup2(pipeFds[1], STDERR_FILENO) >= 0) {
          active = true;
        }
      }
    }
    QByteArray finish() {
      QByteArray out;
      if (active) {
        ::fflush(stderr);
        ::dup2(savedFd, STDERR_FILENO);
        char buf[1024];
        ssize_t n = 0;
        while ((n = ::read(pipeFds[0], buf, sizeof(buf))) > 0) {
          out.append(buf, static_cast<int>(n));
        }
        active = false;
      }
      if (savedFd >= 0) ::close(savedFd);
      if (pipeFds[0] >= 0) ::close(pipeFds[0]);
      if (pipeFds[1] >= 0) ::close(pipeFds[1]);
      savedFd = pipeFds[0] = pipeFds[1] = -1;
      return out;
    }
    ~StderrCapture() {
      if (active || savedFd >= 0 || pipeFds[0] >= 0 || pipeFds[1] >= 0) {
        (void)finish();
      }
    }
  };

  auto countDiagLogsForTarget = [&](const QString &targetSubstr) {
    LogService::instance().flush();
    LogFilter f;
    f.limit = 500;
    const auto evs = LogService::instance().queryLogs(f);
    int cnt = 0;
    for (const auto &ev : evs) {
      if (ev.errorCode == ErrorCode::MetadataTagLibDiagnostic &&
          QString::fromStdString(ev.target).contains(targetSubstr)) {
        ++cnt;
      }
    }
    return cnt;
  };

  QByteArray capturedStderr;
  QString err;
  {
    StderrCapture cap;
    QVERIFY2(ws.registerAndOpenWorkspace(wsDir, err), qPrintable(err));

    // Repeated listing, folder filtering simulation, file details, integrity verification
    for (int i = 0; i < 4; ++i) {
      const auto filesAll = ws.getWorkspaceFiles("");
      QCOMPARE(filesAll.size(), 3);
      const auto filesFb = ws.listWorkspaceFiles("FB");
      QCOMPARE(filesFb.size(), size_t(1));
      QCOMPARE(filesFb[0].metadataParseFailed, true);
      QVERIFY(filesFb[0].metadata.title.empty());
      QCOMPARE(filesFb[0].metadata.sampleRate, 0.0);

      const QVariantMap detFb = ws.getFileDetails("FB/broken_42b.flac");
      QCOMPARE(detFb.value("metadata").toMap().value("metadataParseFailed").toBool(), true);
      QCOMPARE(detFb.value("metadata").toMap().value("title").toString(), QString());

      const QVariantMap detFa = ws.getFileDetails("FA/valid_96k.flac");
      QCOMPARE(detFa.value("metadata").toMap().value("title").toString(), QString("Valid Track A"));
      QCOMPARE(detFa.value("metadata").toMap().value("artist").toString(), QString("Desk32 QA"));
      QCOMPARE(detFa.value("metadata").toMap().value("metadataParseFailed").toBool(), false);

      QVERIFY(ws.verifyWorkspaceIntegrity().isEmpty());
    }

    // Simulate app restart and reopen the same workspace -> state_index cache must prevent re-parse
    ws.simulateAppRestartForTesting();
    QVERIFY2(ws.openWorkspace(wsDir, err), qPrintable(err));
    QCOMPARE(ws.getWorkspaceFiles("").size(), 3);
    QCOMPARE(ws.getFileDetails("FB/broken_42b.flac").value("metadata").toMap().value("metadataParseFailed").toBool(), true);

    capturedStderr = cap.finish();
  }

  // Zero TagLib output on stderr
  QVERIFY2(!capturedStderr.contains("TagLib"),
           qPrintable(QString("Unexpected TagLib stderr: %1").arg(QString::fromUtf8(capturedStderr))));

  // At most 1 aggregated Warning log record for broken_42b.flac across all scans & restart.
  // Note: Distro-packaged TagLib builds with NDEBUG and TRACE_IN_RELEASE=OFF compile out
  // TagLib::debug() (producing 0 native diagnostics while still setting metadataParseFailed=true).
  // Deterministic aggregation/cache/thread-isolation verification is additionally guaranteed below.
  LogService::instance().flush();
  int nativeBrokenDiagCount = 0;
  {
    LogFilter f;
    f.limit = 500;
    const auto evs = LogService::instance().queryLogs(f);
    int brokenDiagCount = 0;
    int validDiagCount = 0;
    for (const auto &ev : evs) {
      if (ev.errorCode == ErrorCode::MetadataTagLibDiagnostic) {
        if (ev.target == brokenFlac.toStdString()) {
          ++brokenDiagCount;
          QCOMPARE(ev.status, std::string("Warning"));
          QVERIFY(ev.message.find("FLAC") != std::string::npos);
          const QJsonObject det =
              QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson)).object();
          QVERIFY(det.value("total_count").toInt() >= 1);
          QVERIFY(!det.value("diagnostics").toArray().isEmpty());
          QCOMPARE(det.value("file_path").toString(), brokenFlac);
        } else if (ev.target == goodFlacA.toStdString() ||
                   ev.target == goodFlacC.toStdString()) {
          ++validDiagCount;
        }
      }
    }
    QVERIFY2(brokenDiagCount == 0 || brokenDiagCount == 1,
             qPrintable(QString("Expected 0 or 1 aggregated native TagLib diag record, got %1")
                            .arg(brokenDiagCount)));
    QCOMPARE(validDiagCount, 0);
    nativeBrokenDiagCount = brokenDiagCount;
  }

  // Verify state_index.json recorded metadata_parse_failed and mtime_ns
  {
    QFile idxFile(wsDir + "/.desk32/state_index.json");
    QVERIFY(idxFile.open(QIODevice::ReadOnly));
    const QJsonObject root = QJsonDocument::fromJson(idxFile.readAll()).object();
    QCOMPARE(root.value("format_version").toInt(), 2);
    bool foundBrokenInIndex = false;
    for (const QJsonValue &v : root.value("files").toArray()) {
      const QJsonObject o = v.toObject();
      if (o.value("relative_path").toString() == "FB/broken_42b.flac") {
        foundBrokenInIndex = true;
        QCOMPARE(o.value("has_metadata_cache").toBool(), true);
        QCOMPARE(o.value("metadata_parse_failed").toBool(), true);
        QVERIFY(o.value("mtime_ns").toInteger() > 0);
      }
    }
    QVERIFY(foundBrokenInIndex);
  }

  // Renaming/adding a .bak copy of the 42-byte FLAC must NOT trigger TagLib parsing
  const QString brokenBak = wsDir + "/FB/broken_42b.flac.bak";
  {
    QFile bakF(brokenBak);
    QVERIFY(bakF.open(QIODevice::WriteOnly));
    QCOMPARE(bakF.write(broken42Bytes), qint64(42));
  }
  {
    StderrCapture cap;
    (void)ws.verifyWorkspaceIntegrity();
    const auto allFiles = ws.getWorkspaceFiles("");
    QCOMPARE(allFiles.size(), 4);
    const QVariantMap detBak = ws.getFileDetails("FB/broken_42b.flac.bak");
    QCOMPARE(detBak.value("metadata").toMap().value("title").toString(), QString());
    capturedStderr = cap.finish();
  }
  QVERIFY(!capturedStderr.contains("TagLib"));
  QCOMPARE(countDiagLogsForTarget("broken_42b.flac.bak"), 0);
  QCOMPARE(countDiagLogsForTarget("broken_42b.flac"), nativeBrokenDiagCount);

  // Diagnostics outside parseTags() (e.g. supportsPropertyEmbedding) must be discarded cleanly with 0 stderr
  {
    StderrCapture cap;
    QVERIFY(!MetadataReader::supportsPropertyEmbedding(brokenFlac.toStdString()));
    capturedStderr = cap.finish();
  }
  QVERIFY(!capturedStderr.contains("TagLib"));
  QCOMPARE(countDiagLogsForTarget("broken_42b.flac"), nativeBrokenDiagCount);

  // Modifying broken_42b.flac invalidates the (path, size, mtime) cache and re-parses once
  {
    QFile bf(brokenFlac);
    QVERIFY(bf.open(QIODevice::Append));
    bf.write("EXTRA_TRUNCATED", 15);
  }
  {
    StderrCapture cap;
    (void)ws.verifyWorkspaceIntegrity();
    QVERIFY(ws.verifyWorkspaceIntegrity().isEmpty());
    QCOMPARE(ws.getFileDetails("FB/broken_42b.flac").value("metadata").toMap().value("metadataParseFailed").toBool(), true);
    capturedStderr = cap.finish();
  }
  QVERIFY(!capturedStderr.contains("TagLib"));
  QCOMPARE(countDiagLogsForTarget("broken_42b.flac"), nativeBrokenDiagCount * 2);

  // Thread-safe concurrent parseTags calls attribute diagnostics strictly to each file
  const QString brokenFlac2 = srcDir + "/concurrent_broken.flac";
  {
    QFile bf2(brokenFlac2);
    QVERIFY(bf2.open(QIODevice::WriteOnly));
    QCOMPARE(bf2.write(broken42Bytes), qint64(42));
  }
  {
    StderrCapture cap;
    TrackMetadata mBroken, mGood;
    std::thread t1([&]() { mBroken = MetadataReader::parseTags(brokenFlac2.toStdString()); });
    std::thread t2([&]() { mGood = MetadataReader::parseTags(goodFlacA.toStdString()); });
    t1.join();
    t2.join();
    capturedStderr = cap.finish();
    QVERIFY(mBroken.metadataParseFailed);
    QVERIFY(!mGood.metadataParseFailed);
    QCOMPARE(QString::fromStdString(mGood.title), QString("Valid Track A"));
  }
  QVERIFY(!capturedStderr.contains("TagLib"));
  QCOMPARE(countDiagLogsForTarget("concurrent_broken.flac"), nativeBrokenDiagCount);
  QCOMPARE(countDiagLogsForTarget("valid_96k.flac"), 0);

  // Clean up first workspace
  QVERIFY(ws.unregisterWorkspaceFromUi(wsDir));

  // Unconditional deterministic verification of TagLib diagnostic aggregation, suppression,
  // cache gating, and thread-local attribution (independent of distro NDEBUG/TRACE_IN_RELEASE)
  {
    struct ProbeGuard {
      ~ProbeGuard() { MetadataReader::setParseDiagnosticProbeForTesting({}); }
    } probeGuard;

    // 1. Diagnostics dispatched outside parseTags() must be suppressed with 0 stderr & 0 logs
    {
      StderrCapture cap;
      MetadataReader::dispatchDebugMessageForTesting("TagLib outside parseTags suppression probe");
      capturedStderr = cap.finish();
    }
    QVERIFY(!capturedStderr.contains("TagLib"));
    QCOMPARE(countDiagLogsForTarget("suppression probe"), 0);

    const QString aggWsDir = m_tempDir->filePath("ws_taglib_agg_probe");
    const QString aggSrcDir = m_tempDir->filePath("src_taglib_agg_probe");
    QDir().mkpath(aggWsDir + "/FA");
    QDir().mkpath(aggWsDir + "/FB");
    QDir().mkpath(aggSrcDir);

    const QString aggGoodFlac = aggWsDir + "/FA/agg_valid.flac";
    QVERIFY(QFile::copy(goodFlacA, aggGoodFlac));

    const QString aggBrokenFlac = aggWsDir + "/FB/agg_broken_42b.flac";
    {
      QFile bf(aggBrokenFlac);
      QVERIFY(bf.open(QIODevice::WriteOnly));
      QCOMPARE(bf.write(broken42Bytes), qint64(42));
    }
    const QString aggConcurrentFlac = aggSrcDir + "/concurrent_agg_broken.flac";
    {
      QFile bf(aggConcurrentFlac);
      QVERIFY(bf.open(QIODevice::WriteOnly));
      QCOMPARE(bf.write(broken42Bytes), qint64(42));
    }

    MetadataReader::setParseDiagnosticProbeForTesting(
        [&](const std::string &path) {
          if (path == aggBrokenFlac.toStdString() ||
              path == aggConcurrentFlac.toStdString()) {
            MetadataReader::dispatchDebugMessageForTesting(
                "FLAC::File::scan() -- Failed to read a block header");
            MetadataReader::dispatchDebugMessageForTesting(
                "FLAC::File::scan() -- Failed to read a block header");
            MetadataReader::dispatchDebugMessageForTesting(
                "FLAC::File::scan() -- FLAC stream corrupted");
          }
        });

    // Simulate app restart before opening a second distinct workspace in the same test
    ws.simulateAppRestartForTesting();

    {
      StderrCapture cap;
      QVERIFY2(ws.registerAndOpenWorkspace(aggWsDir, err), qPrintable(err));
      for (int i = 0; i < 4; ++i) {
        QCOMPARE(ws.getWorkspaceFiles("").size(), 2);
        const auto det = ws.getFileDetails("FB/agg_broken_42b.flac");
        QCOMPARE(det.value("metadata").toMap().value("metadataParseFailed").toBool(), true);
        QVERIFY(ws.verifyWorkspaceIntegrity().isEmpty());
      }
      ws.simulateAppRestartForTesting();
      QVERIFY2(ws.openWorkspace(aggWsDir, err), qPrintable(err));
      QCOMPARE(ws.getFileDetails("FB/agg_broken_42b.flac")
                   .value("metadata").toMap().value("metadataParseFailed").toBool(),
               true);
      capturedStderr = cap.finish();
    }
    QVERIFY(!capturedStderr.contains("TagLib"));

    LogService::instance().flush();
    {
      LogFilter f;
      f.limit = 500;
      const auto evs = LogService::instance().queryLogs(f);
      int aggCount = 0;
      int aggValidCount = 0;
      for (const auto &ev : evs) {
        if (ev.errorCode == ErrorCode::MetadataTagLibDiagnostic) {
          if (ev.target == aggBrokenFlac.toStdString()) {
            ++aggCount;
            QCOMPARE(ev.status, std::string("Warning"));
            const QJsonObject det =
                QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson)).object();
            QVERIFY(det.value("total_count").toInt() >= 3);
            QVERIFY(det.value("diagnostics").toArray().size() >= 2);
            QCOMPARE(det.value("file_path").toString(), aggBrokenFlac);
          } else if (ev.target == aggGoodFlac.toStdString()) {
            ++aggValidCount;
          }
        }
      }
      QCOMPARE(aggCount, 1);
      QCOMPARE(aggValidCount, 0);
    }

    // Extension gate: .bak copy must not emit diagnostics
    const QString aggBak = aggWsDir + "/FB/agg_broken_42b.flac.bak";
    {
      QFile bakF(aggBak);
      QVERIFY(bakF.open(QIODevice::WriteOnly));
      QCOMPARE(bakF.write(broken42Bytes), qint64(42));
    }
    {
      StderrCapture cap;
      (void)ws.verifyWorkspaceIntegrity();
      QCOMPARE(ws.getWorkspaceFiles("").size(), 3);
      capturedStderr = cap.finish();
    }
    QVERIFY(!capturedStderr.contains("TagLib"));
    QCOMPARE(countDiagLogsForTarget("agg_broken_42b.flac.bak"), 0);
    QCOMPARE(countDiagLogsForTarget("agg_broken_42b.flac"), 1);

    // Modifying file invalidates cache and emits exactly 1 more aggregated record
    {
      QFile bf(aggBrokenFlac);
      QVERIFY(bf.open(QIODevice::Append));
      bf.write("EXTRA_TRUNCATED", 15);
    }
    {
      StderrCapture cap;
      (void)ws.verifyWorkspaceIntegrity();
      QVERIFY(ws.verifyWorkspaceIntegrity().isEmpty());
      capturedStderr = cap.finish();
    }
    QVERIFY(!capturedStderr.contains("TagLib"));
    QCOMPARE(countDiagLogsForTarget("agg_broken_42b.flac"), 2);

    // Thread-local concurrent isolation
    {
      StderrCapture cap;
      TrackMetadata mBroken, mGood;
      std::thread t1([&]() { mBroken = MetadataReader::parseTags(aggConcurrentFlac.toStdString()); });
      std::thread t2([&]() { mGood = MetadataReader::parseTags(aggGoodFlac.toStdString()); });
      t1.join();
      t2.join();
      capturedStderr = cap.finish();
      QVERIFY(mBroken.metadataParseFailed);
      QVERIFY(!mGood.metadataParseFailed);
      QCOMPARE(QString::fromStdString(mGood.title), QString("Valid Track A"));
    }
    QVERIFY(!capturedStderr.contains("TagLib"));
    QCOMPARE(countDiagLogsForTarget("concurrent_agg_broken.flac"), 1);
    QCOMPARE(countDiagLogsForTarget("agg_valid.flac"), 0);

    QVERIFY(ws.unregisterWorkspaceFromUi(aggWsDir));
  }
}

void TestWorkspaceV381::testWatcherCoalescingOnBulkExternalDelete() {
  auto &ws = WorkspaceManager::instance();
  const QString wsDir = m_tempDir->filePath("ws_bulk_delete");
  const QString srcDir = m_tempDir->filePath("src_bulk_delete");
  QDir().mkpath(wsDir);
  QDir().mkpath(srcDir);

  // Create a valid WAV template, a valid tagged FLAC, a 42-byte broken FLAC, and 48 WAV files
  const QString templateWav = srcDir + "/template.wav";
  QVERIFY(createTestWav(templateWav, 48000.0, 2400, 440.0));

  const QString goodFlac = wsDir + "/keep_valid.flac";
  {
    QProcess proc;
    proc.start(QStringLiteral("ffmpeg"),
               {QStringLiteral("-y"), QStringLiteral("-v"),
                QStringLiteral("quiet"), QStringLiteral("-i"), templateWav,
                QStringLiteral("-c:a"), QStringLiteral("flac"),
                QStringLiteral("-metadata"), QStringLiteral("title=Keep Valid"),
                goodFlac});
    QVERIFY(proc.waitForFinished(10000) && proc.exitCode() == 0 &&
            QFile::exists(goodFlac));
  }

  static constexpr uint8_t kBroken42Raw[42] = {
      'f', 'L', 'a', 'C',
      0x00, 0x00, 0x00, 0x22, // isLastBlock=0, type=STREAMINFO(0), length=34
      0x10, 0x00, 0x10, 0x00, // min/max block size = 4096
      0x00, 0x00, 0x00,       // min frame size = 0
      0x00, 0x00, 0x00,       // max frame size = 0
      0x17, 0x70, 0x03, 0x70, // 96000 Hz, 2 ch, 24-bit
      0x00, 0x00, 0x25, 0x80, // total samples = 9600
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
  };
  const QByteArray broken42Bytes(reinterpret_cast<const char *>(kBroken42Raw),
                                 sizeof(kBroken42Raw));
  const QString brokenFlac = wsDir + "/keep_broken_42b.flac";
  {
    QFile bf(brokenFlac);
    QVERIFY(bf.open(QIODevice::WriteOnly));
    QCOMPARE(bf.write(broken42Bytes), qint64(42));
  }

  struct ProbeGuard {
    ~ProbeGuard() { MetadataReader::setParseDiagnosticProbeForTesting({}); }
  } probeGuard;
  MetadataReader::setParseDiagnosticProbeForTesting([&](const std::string &path) {
    if (path == brokenFlac.toStdString()) {
      MetadataReader::dispatchDebugMessageForTesting(
          "FLAC::File::scan() -- Failed to read a block header");
    }
  });

  QStringList bulkPaths;
  for (int i = 0; i < 48; ++i) {
    const QString dst = wsDir + QString("/bulk_%1.wav").arg(i, 3, 10, QChar('0'));
    QVERIFY(QFile::copy(templateWav, dst));
    bulkPaths.append(dst);
  }

  // Open workspace and let initial QFileSystemWatcher addPaths settle
  QString err;
  QVERIFY2(ws.registerAndOpenWorkspace(wsDir, err), qPrintable(err));
  QCoreApplication::processEvents();
  QTest::qWait(50);

  QCOMPARE(ws.watcherVerificationCountForTesting(), uint64_t(0));
  QCOMPARE(ws.externalModificationCount(), 0);

  // Externally delete 40 files in a tight burst
  for (int i = 0; i < 40; ++i) {
    QVERIFY(QFile::remove(bulkPaths[i]));
  }

  // Debounced watcher verification must detect all 40 removals without locking up UI
  QTRY_VERIFY_WITH_TIMEOUT(ws.externalModificationCount() == 40, 5000);
  const uint64_t verifyCountAfterBurst = ws.watcherVerificationCountForTesting();
  QVERIFY2(verifyCountAfterBurst >= 1 && verifyCountAfterBurst <= 2,
           qPrintable(QString("Expected coalesced watcher verification (1-2), got %1")
                          .arg(verifyCountAfterBurst)));

  // Wait beyond debounce window to confirm .desk32/state_index.json write does NOT re-enter
  QTest::qWait(350);
  QCOMPARE(ws.watcherVerificationCountForTesting(), verifyCountAfterBurst);

  // Verify LogService recorded 40 ExternalModification warnings and did NOT re-parse keep_broken_42b.flac
  LogService::instance().flush();
  LogFilter f;
  f.limit = 500;
  const auto evs = LogService::instance().queryLogs(f);
  int extModBulkCount = 0;
  int brokenDiagCount = 0;
  for (const auto &ev : evs) {
    if (ev.errorCode == ErrorCode::WorkspaceExternalModification &&
        ev.target.rfind("bulk_", 0) == 0) {
      ++extModBulkCount;
    }
    if (ev.errorCode == ErrorCode::MetadataTagLibDiagnostic &&
        ev.target == brokenFlac.toStdString()) {
      ++brokenDiagCount;
    }
  }
  QCOMPARE(extModBulkCount, 40);
  QCOMPARE(brokenDiagCount, 1);

  // Remaining valid FLAC still reads tags cleanly
  const auto detGood = ws.getFileDetails("keep_valid.flac");
  QCOMPARE(detGood.value("metadata").toMap().value("title").toString(),
           QString("Keep Valid"));

  QVERIFY(ws.unregisterWorkspaceFromUi(wsDir));
}

QTEST_GUILESS_MAIN(TestWorkspaceV381)
#include "test_workspace_v381.moc"
