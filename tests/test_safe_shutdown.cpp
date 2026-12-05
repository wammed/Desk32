#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QProcess>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QUrl>

#include <chrono>
#include <condition_variable>
#include <csignal>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "core/EngineController.hpp"
#include "core/LanguageManager.hpp"
#include "core/SettingsManager.hpp"
#include "core/ShutdownController.hpp"
#include "core/log/LogRepository.hpp"
#include "core/log/LogService.hpp"
#include "engine/preset/PresetManager.hpp"
#include "engine/render/RenderEngine.hpp"
#include "engine/render/RenderSequenceManager.hpp"
#include "engine/workspace/WorkspaceManager.hpp"

using desk32::core::EngineController;
using desk32::core::SettingsManager;
using desk32::core::ShutdownController;
using desk32::core::log::LogFilter;
using desk32::core::log::LogRepository;
using desk32::core::log::LogService;
using desk32::engine::preset::PresetManager;
using desk32::engine::render::RenderEngine;
using desk32::engine::render::RenderWorkerState;
using desk32::engine::workspace::WorkspaceManager;

namespace {

QByteArray sha256OfFile(const QString &path) {
  QFile f(path);
  if (!f.open(QIODevice::ReadOnly)) {
    return {};
  }
  return QCryptographicHash::hash(f.readAll(), QCryptographicHash::Sha256)
      .toHex();
}

} // namespace

class TestSafeShutdown : public QObject {
  Q_OBJECT

private:
  /// Holds RenderEngine deterministically in Rendering state until cancelled or
  /// released, avoiding fast-build races where a short WAV finishes rendering
  /// before QTRY_VERIFY(ctrl.isRendering()) polls after its initial sleep.
  class ScopedRenderHoldGate {
  public:
    explicit ScopedRenderHoldGate(RenderEngine &engine, int waitLimitMs = 10000)
        : m_engine(engine), m_state(std::make_shared<State>()) {
      m_state->waitLimitMs = waitLimitMs;
      auto state = m_state;
      auto cleanupState = m_state;
      m_engine.setTestTaskHook(
          [state](const QString &, RenderWorkerState wState,
                  const std::atomic<bool> &cancelFlag) {
            if (wState != RenderWorkerState::Rendering) {
              return;
            }
            std::unique_lock<std::mutex> lock(state->mtx);
            if (state->entered) {
              return;
            }
            state->entered = true;
            state->cv.notify_all();
            const auto deadline =
                std::chrono::steady_clock::now() +
                std::chrono::milliseconds(state->waitLimitMs);
            while (!state->released &&
                   !cancelFlag.load(std::memory_order_acquire)) {
              if (std::chrono::steady_clock::now() >= deadline) {
                break;
              }
              state->cv.wait_for(lock, std::chrono::milliseconds(10));
            }
          },
          [cleanupState]() {
            std::lock_guard<std::mutex> lock(cleanupState->mtx);
            cleanupState->released = true;
            cleanupState->cv.notify_all();
          });
    }

    ~ScopedRenderHoldGate() { clear(); }

    void clear() {
      release();
      m_engine.clearTestTaskHook();
    }

    ScopedRenderHoldGate(const ScopedRenderHoldGate &) = delete;
    ScopedRenderHoldGate &operator=(const ScopedRenderHoldGate &) = delete;

    bool waitUntilEntered(int timeoutMs = 2000) {
      std::unique_lock<std::mutex> lock(m_state->mtx);
      return m_state->cv.wait_for(
          lock, std::chrono::milliseconds(timeoutMs),
          [this]() { return m_state->entered; });
    }

    void release() {
      std::lock_guard<std::mutex> lock(m_state->mtx);
      m_state->released = true;
      m_state->cv.notify_all();
    }

  private:
    struct State {
      std::mutex mtx;
      std::condition_variable cv;
      bool entered{false};
      bool released{false};
      int waitLimitMs{10000};
    };

    RenderEngine &m_engine;
    std::shared_ptr<State> m_state;
  };

private slots:
  void initTestCase();
  void cleanupTestCase();
  void init();
  void cleanup();

  void testQmlTopBarAndModalCompilationAndLayout();
  void testModalDefaultFocusEnterEscAndTabAcrossPhases();
  void testNormalAndPlayingShutdownFadeLogAndLockRelease();
  void testDirectModeShutdownFade();
  void testReentrancyAndWindowCloseInterception();
  void testRenderInProgressAbortAndRollback();
  void testFolderImportAbortDiscardsTempAndKeepsCommitted();
  void testAtomicWorkspaceOpWaitAndAutoExit();
  void testTimeoutDefenseLogsWarningAndCompletes();
  void testUnixSignalSigtermTriggersSafeShutdown();

private:
  void reinitEngineAndLogs(const QString &tag);
  QString createTestWav(const QString &path, double durationSec = 0.5);

  std::unique_ptr<QTemporaryDir> m_tempDir;
  std::unique_ptr<QQmlEngine> m_qmlEngine;
  QString m_activeDbPath;
};

QString TestSafeShutdown::createTestWav(const QString &path,
                                        double durationSec) {
  QProcess ff;
  ff.start(
      QStringLiteral("ffmpeg"),
      {QStringLiteral("-y"), QStringLiteral("-f"), QStringLiteral("lavfi"),
       QStringLiteral("-i"),
       QString("sine=frequency=440:duration=%1").arg(durationSec, 0, 'f', 2),
       QStringLiteral("-ar"), QStringLiteral("48000"), QStringLiteral("-ac"),
       QStringLiteral("2"), path});
  if (!ff.waitForFinished(10000) || ff.exitCode() != 0) {
    return {};
  }
  return path;
}

void TestSafeShutdown::reinitEngineAndLogs(const QString &tag) {
  ShutdownController::instance().resetForTesting();
  ShutdownController::instance().setSkipAppQuitForTesting(true);

  m_activeDbPath = m_tempDir->path() + QStringLiteral("/%1_logs.db").arg(tag);
  LogService::instance().stop();
  QVERIFY(LogService::instance().start(m_activeDbPath));

  SettingsManager::instance().resetForTesting();
  SettingsManager::instance().setConfigFilePathForTesting(
      m_tempDir->path() + QStringLiteral("/%1_settings.json").arg(tag));
  QVERIFY(SettingsManager::instance().load());

  PresetManager::instance().setCustomRootPath(
      m_tempDir->path() + QStringLiteral("/%1_presets").arg(tag));
  RenderEngine::instance().restartForTesting();
  WorkspaceManager::instance().setConfigFilePathForTesting(
      m_tempDir->path() + QStringLiteral("/%1_workspaces.json").arg(tag));
  WorkspaceManager::instance().resetForTesting();

  QVERIFY(EngineController::instance().initialize(/*offlineMode=*/true));
}

void TestSafeShutdown::cleanupTestCase() {
  m_qmlEngine.reset();
  RenderEngine::instance().stop();
  WorkspaceManager::instance().closeWorkspaceForShutdown();
  LogService::instance().stop();
}

void TestSafeShutdown::initTestCase() {
  QQuickStyle::setStyle(QStringLiteral("Basic"));
  m_tempDir = std::make_unique<QTemporaryDir>();
  QVERIFY(m_tempDir->isValid());

  qmlRegisterSingletonInstance("Desk32.Core", 1, 0, "SettingsManager",
                               &SettingsManager::instance());
  qmlRegisterSingletonInstance("Desk32.Core", 1, 0, "LanguageManager",
                               &LanguageManager::instance());
  qmlRegisterSingletonInstance("Desk32.Core", 1, 0, "EngineController",
                               &EngineController::instance());
  qmlRegisterSingletonInstance("Desk32.Core", 1, 0, "LogService",
                               &LogService::instance());
  qmlRegisterSingletonInstance("Desk32.Core", 1, 0, "WorkspaceManager",
                               &WorkspaceManager::instance());
  qmlRegisterSingletonInstance("Desk32.Core", 1, 0, "ShutdownController",
                               &ShutdownController::instance());

  reinitEngineAndLogs(QStringLiteral("bootstrap"));
  m_qmlEngine = std::make_unique<QQmlEngine>();
}

void TestSafeShutdown::init() {
  ShutdownController::instance().resetForTesting();
  ShutdownController::instance().setSkipAppQuitForTesting(true);
}

void TestSafeShutdown::cleanup() {
  EngineController::instance().setTestAudioShutdownDelayMs(0);
  RenderEngine::instance().resetTaskInfo();
}

void TestSafeShutdown::testQmlTopBarAndModalCompilationAndLayout() {
  const QStringList qmlPaths = {
      QStringLiteral(DESK32_SOURCE_DIR "/qml/components/TopConsoleBar.qml"),
      QStringLiteral(DESK32_SOURCE_DIR "/qml/components/SafeExitModal.qml"),
      QStringLiteral(DESK32_SOURCE_DIR "/qml/Main.qml"),
  };
  for (const QString &path : qmlPaths) {
    QQmlComponent comp(m_qmlEngine.get(), QUrl::fromLocalFile(path));
    if (comp.isError()) {
      qWarning() << path << comp.errors();
    }
    QVERIFY2(comp.status() == QQmlComponent::Ready,
             qPrintable(path + ": " + comp.errorString()));

    QFile f(path);
    QVERIFY(f.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString src = QString::fromUtf8(f.readAll());
    QVERIFY(!src.contains(QStringLiteral("NumberAnimation")));
    QVERIFY(!src.contains(QStringLiteral("ColorAnimation")));
    QVERIFY(!src.contains(QStringLiteral("FastBlur")));
    QVERIFY(!src.contains(QStringLiteral("GaussianBlur")));
  }

  QQmlComponent topBarComp(
      m_qmlEngine.get(),
      QUrl::fromLocalFile(QStringLiteral(DESK32_SOURCE_DIR
                                         "/qml/components/TopConsoleBar.qml")));
  std::unique_ptr<QObject> topBarObj(topBarComp.create());
  QVERIFY(topBarObj != nullptr);
  auto *topBarItem = qobject_cast<QQuickItem *>(topBarObj.get());
  QVERIFY(topBarItem != nullptr);
  topBarItem->setWidth(2560);
  topBarItem->setHeight(56);
  QCoreApplication::processEvents();

  auto *exitBtn =
      topBarObj->findChild<QQuickItem *>(QStringLiteral("safeExitButton"));
  QVERIFY(exitBtn != nullptr);
  QVERIFY(exitBtn->property("enabled").toBool());
  QVERIFY(exitBtn->implicitWidth() >= 80.0);
  QVERIFY(exitBtn->x() + exitBtn->width() <= 2560.0);
  QVERIFY(exitBtn->x() > 2000.0); // Rightmost end of WQHD top bar
}

void TestSafeShutdown::testNormalAndPlayingShutdownFadeLogAndLockRelease() {
  reinitEngineAndLogs(QStringLiteral("normal_play"));
  auto &ws = WorkspaceManager::instance();
  auto &ctrl = EngineController::instance();
  auto &sc = ShutdownController::instance();

  // Open a workspace so we verify exclusive flock release & unchanged
  // permissions
  const QString wsDir = m_tempDir->path() + QStringLiteral("/ws_lock_test");
  QVERIFY(QDir().mkpath(wsDir));
  QString wsErr;
  QVERIFY2(ws.registerAndOpenWorkspace(wsDir, wsErr), qPrintable(wsErr));
  QVERIFY(ws.hasOpenWorkspace());

  struct stat wsStatBefore{};
  QVERIFY(::stat(wsDir.toUtf8().constData(), &wsStatBefore) == 0);

  // Start playback on Deck A using synthetic track
  QVERIFY(ctrl.deckManager() != nullptr);
  auto *deckA = ctrl.deckManager()->deck('A');
  QVERIFY(deckA != nullptr);
  desk32::engine::deck::TrackInfo synInfo;
  synInfo.path = "synthetic://sine";
  synInfo.sampleRate = 48000.0;
  synInfo.channels = 2;
  synInfo.totalFrames = 48000;
  QVERIFY(deckA->loadTrack(synInfo, 48000.0));
  ctrl.play(QStringLiteral("A"));
  QVERIFY(ctrl.isAnyDeckPlaying());

  // Request shutdown -> State 3 ConfirmNormal with playbackActiveAtPrompt ==
  // true
  sc.requestShutdown(QStringLiteral("ui_button"));
  QCOMPARE(sc.phase(),
           static_cast<int>(ShutdownController::ShutdownPhase::ConfirmNormal));
  QVERIFY(sc.isDialogOpen());
  QVERIFY(sc.playbackActiveAtPrompt());
  QVERIFY(!sc.isShuttingDown());

  // Confirm normal exit
  QSignalSpy doneSpy(&sc, &ShutdownController::shutdownCompleted);
  sc.confirmNormalExit();
  QVERIFY(sc.isShuttingDown());

  // Pipeline shutdown mute must be engaged immediately (anti-pop)
  QVERIFY(ctrl.pipeline() == nullptr || ctrl.pipeline()->shutdownMute());

  QVERIFY(doneSpy.wait(5000));
  QVERIFY(sc.hasCompletedShutdown());
  QVERIFY(sc.allowWindowClose());
  QVERIFY(!ws.hasOpenWorkspace());
  QVERIFY(ctrl.deckManager() == nullptr);
  QVERIFY(ctrl.audioOutput() == nullptr);

  // Verify settings file was written atomically to disk
  QVERIFY(QFileInfo::exists(SettingsManager::instance().configFilePath()));

  // Verify workspace directory permissions/owner are unchanged
  struct stat wsStatAfter{};
  QVERIFY(::stat(wsDir.toUtf8().constData(), &wsStatAfter) == 0);
  QCOMPARE(wsStatAfter.st_mode, wsStatBefore.st_mode);
  QCOMPARE(wsStatAfter.st_uid, wsStatBefore.st_uid);
  QCOMPARE(wsStatAfter.st_gid, wsStatBefore.st_gid);

  // Verify another process / fd can acquire flock immediately (no lock leak)
  const QString lockFilePath =
      wsDir + QStringLiteral("/.desk32/workspace.lock");
  const int probeFd =
      ::open(lockFilePath.toUtf8().constData(), O_RDWR | O_CLOEXEC);
  QVERIFY(probeFd >= 0);
  QCOMPARE(::flock(probeFd, LOCK_EX | LOCK_NB), 0);
  ::flock(probeFd, LOCK_UN);
  ::close(probeFd);

  // Verify SessionEnd event was flushed and committed in SQLite
  {
    LogRepository repo(QStringLiteral("VerifyNormalShutdownLogConn"));
    QVERIFY(repo.open(m_activeDbPath));
    LogFilter f;
    f.category = "Session";
    const auto events = repo.queryEvents(f);
    bool foundSessionEnd = false;
    for (const auto &ev : events) {
      if (ev.operation == "SessionEnd") {
        foundSessionEnd = true;
        QCOMPARE(QString::fromStdString(ev.status), QStringLiteral("Success"));
        const QJsonObject det =
            QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson))
                .object();
        QCOMPARE(det.value(QStringLiteral("reason")).toString(),
                 QStringLiteral("ui_button"));
      }
    }
    QVERIFY(foundSessionEnd);
    repo.close();
  }
}

void TestSafeShutdown::testDirectModeShutdownFade() {
  reinitEngineAndLogs(QStringLiteral("direct_fade"));
  auto &ctrl = EngineController::instance();
  ctrl.setDirectModeEnabled(true);
  auto *deckA = ctrl.deckManager()->deck('A');
  QVERIFY(deckA != nullptr);
  desk32::engine::deck::TrackInfo synInfo;
  synInfo.path = "synthetic://sine";
  synInfo.sampleRate = 48000.0;
  synInfo.channels = 2;
  synInfo.totalFrames = 48000;
  QVERIFY(deckA->loadTrack(synInfo, 48000.0));
  ctrl.play(QStringLiteral("A"));

  // Engage shutdown mute and render blocks in Direct Mode; amplitude must ramp
  // to 0
  ctrl.beginAudioFadeOutForShutdown();
  std::vector<float> buf(4096 * 2, 0.0f);
  ctrl.renderOfflineBlock(buf.data(), 4096);
  float tailPeak = 0.0f;
  for (size_t i = 4000 * 2; i < buf.size(); ++i) {
    tailPeak = std::max(tailPeak, std::abs(buf[i]));
  }
  QVERIFY2(tailPeak < 1e-4f,
           "Direct Mode output must fade smoothly to silence on shutdown");
}

void TestSafeShutdown::testReentrancyAndWindowCloseInterception() {
  reinitEngineAndLogs(QStringLiteral("reentrancy"));
  auto &sc = ShutdownController::instance();

  QSignalSpy stateSpy(&sc, &ShutdownController::stateChanged);
  sc.requestShutdown(QStringLiteral("window_close"));
  QCOMPARE(sc.phase(),
           static_cast<int>(ShutdownController::ShutdownPhase::ConfirmNormal));
  QCOMPARE(stateSpy.count(), 1);
  QVERIFY(!sc.allowWindowClose());

  // Pressing EXIT or Ctrl+Q repeatedly while dialog is open must not duplicate
  // dialogs
  sc.requestShutdown(QStringLiteral("ui_button"));
  sc.requestShutdown(QStringLiteral("shortcut_ctrl_q"));
  QCOMPARE(stateSpy.count(), 1);
  QCOMPARE(sc.shutdownReason(), QStringLiteral("window_close"));

  sc.cancelShutdownRequest();
  QCOMPARE(sc.phase(),
           static_cast<int>(ShutdownController::ShutdownPhase::Idle));

  QSignalSpy doneSpy(&sc, &ShutdownController::shutdownCompleted);
  sc.requestShutdown(QStringLiteral("shortcut_ctrl_q"));
  sc.confirmNormalExit();
  // Further requests during ShuttingDown are ignored cleanly
  sc.requestShutdown(QStringLiteral("ui_button"));
  QVERIFY(doneSpy.wait(5000));
  QVERIFY(sc.allowWindowClose());
}

void TestSafeShutdown::testRenderInProgressAbortAndRollback() {
  reinitEngineAndLogs(QStringLiteral("render_abort"));
  auto &ws = WorkspaceManager::instance();
  auto &ctrl = EngineController::instance();
  auto &sc = ShutdownController::instance();

  const QString wsDir = m_tempDir->path() + QStringLiteral("/ws_render_abort");
  const QString srcDir =
      m_tempDir->path() + QStringLiteral("/src_render_abort");
  QVERIFY(QDir().mkpath(wsDir));
  QVERIFY(QDir().mkpath(srcDir));
  const QString origWav =
      createTestWav(srcDir + QStringLiteral("/master.wav"), 3.0);
  QVERIFY(!origWav.isEmpty());
  const QByteArray origHash = sha256OfFile(origWav);

  QString wsErr;
  QVERIFY2(ws.registerAndOpenWorkspace(wsDir, wsErr), qPrintable(wsErr));
  const auto imp = ws.importFile(origWav);
  QCOMPARE(static_cast<int>(imp.status), 0);
  QVERIFY(ctrl.loadTrack(QStringLiteral("A"), imp.destPath));

  // Start a real render task and hold it deterministically in Rendering state
  // until shutdown cancellation wakes it up.
  ScopedRenderHoldGate renderGate(ctrl.renderEngine());
  const QString taskId = ctrl.startTrackRender(QStringLiteral("A"));
  QVERIFY(!taskId.isEmpty());
  QVERIFY(renderGate.waitUntilEntered(2000));
  QVERIFY(ctrl.isRendering());

  // Request shutdown -> State 2 ConfirmCancellable
  sc.requestShutdown(QStringLiteral("ui_button"));
  QCOMPARE(
      sc.phase(),
      static_cast<int>(ShutdownController::ShutdownPhase::ConfirmCancellable));
  QVERIFY(sc.renderActiveAtPrompt());

  QSignalSpy doneSpy(&sc, &ShutdownController::shutdownCompleted);
  sc.confirmAbortJobsAndExit();
  QVERIFY(doneSpy.wait(5000));

  // Original file outside workspace (SYS-08) must be untouched
  QCOMPARE(sha256OfFile(origWav), origHash);

  // No staging dirs or partial render output directories left inside workspace
  const QStringList leftEntries =
      QDir(wsDir).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
  for (const QString &entry : leftEntries) {
    QVERIFY2(!entry.startsWith(QStringLiteral(".desk32_staging_")),
             qPrintable("Staging dir left behind: " + entry));
    QVERIFY2(
        !entry.contains(QStringLiteral("master")),
        qPrintable("Aborted render output dir should not exist: " + entry));
  }
}

void TestSafeShutdown::testFolderImportAbortDiscardsTempAndKeepsCommitted() {
  reinitEngineAndLogs(QStringLiteral("import_abort"));
  auto &ws = WorkspaceManager::instance();
  auto &sc = ShutdownController::instance();

  const QString wsDir = m_tempDir->path() + QStringLiteral("/ws_import_abort");
  const QString srcDir =
      m_tempDir->path() + QStringLiteral("/src_import_folder");
  QVERIFY(QDir().mkpath(wsDir));
  QVERIFY(QDir().mkpath(srcDir));
  for (int i = 1; i <= 6; ++i) {
    QVERIFY(!createTestWav(srcDir + QStringLiteral("/track_%1.wav").arg(i), 0.2)
                 .isEmpty());
  }

  QString wsErr;
  QVERIFY2(ws.registerAndOpenWorkspace(wsDir, wsErr), qPrintable(wsErr));

  ws.startImportFolderAsync(srcDir);
  QVERIFY(ws.isFolderImportInProgress());

  sc.requestShutdown(QStringLiteral("ui_button"));
  QCOMPARE(
      sc.phase(),
      static_cast<int>(ShutdownController::ShutdownPhase::ConfirmCancellable));
  QVERIFY(sc.folderImportActiveAtPrompt());

  QSignalSpy doneSpy(&sc, &ShutdownController::shutdownCompleted);
  sc.confirmAbortJobsAndExit();
  QVERIFY(doneSpy.wait(5000));

  // Temp directory inside .desk32/tmp must not contain leftover import_* files
  const QString tmpDir = wsDir + QStringLiteral("/.desk32/tmp");
  const QStringList leftovers = QDir(tmpDir).entryList(
      QStringList{QStringLiteral("import_*")}, QDir::Files);
  QVERIFY(leftovers.isEmpty());
  QVERIFY(!ws.hasOpenWorkspace());
}

void TestSafeShutdown::testAtomicWorkspaceOpWaitAndAutoExit() {
  reinitEngineAndLogs(QStringLiteral("atomic_wait"));
  auto &ws = WorkspaceManager::instance();
  auto &sc = ShutdownController::instance();
  sc.setTimeoutsForTesting(3000, 3000, 80);

  ws.beginSimulatedAtomicOpForTesting(QStringLiteral("Rollback"));
  QVERIFY(ws.isAtomicOperationInProgress());

  // State 1: warning dialog (cannot force-abort)
  sc.requestShutdown(QStringLiteral("ui_button"));
  QCOMPARE(sc.phase(),
           static_cast<int>(ShutdownController::ShutdownPhase::ConfirmAtomic));
  QCOMPARE(sc.activeAtomicOperation(), QStringLiteral("Rollback"));

  sc.confirmWaitForAtomicAndExit();
  QCOMPARE(
      sc.phase(),
      static_cast<int>(ShutdownController::ShutdownPhase::WaitingForAtomic));
  QVERIFY(sc.isWaitingForAtomic());
  QVERIFY(!sc.isShuttingDown());

  // Wait past extreme hang threshold (80ms for test) -> ExtremeAtomicHangPrompt
  QTRY_COMPARE_WITH_TIMEOUT(
      sc.phase(),
      static_cast<int>(
          ShutdownController::ShutdownPhase::ExtremeAtomicHangPrompt),
      1000);
  QVERIFY(sc.isForceExitOptionAvailable());

  // Completing the atomic op still automatically transitions into safe shutdown
  QSignalSpy doneSpy(&sc, &ShutdownController::shutdownCompleted);
  ws.endSimulatedAtomicOpForTesting();
  QVERIFY(doneSpy.wait(5000));
  QVERIFY(sc.hasCompletedShutdown());
}

void TestSafeShutdown::testTimeoutDefenseLogsWarningAndCompletes() {
  reinitEngineAndLogs(QStringLiteral("timeout_def"));
  auto &ctrl = EngineController::instance();
  auto &sc = ShutdownController::instance();

  // Simulate hung audio output & decoder worker exceeding 50ms test timeout
  sc.setTimeoutsForTesting(50, 50, 15000);
  ctrl.setTestAudioShutdownDelayMs(200);
  if (auto *deckA = ctrl.deckManager()->deck('A')) {
    deckA->setWorkerTestStopDelayMs(200);
  }

  QSignalSpy doneSpy(&sc, &ShutdownController::shutdownCompleted);
  sc.requestShutdown(QStringLiteral("ui_button"));
  sc.confirmNormalExit();
  QVERIFY(doneSpy.wait(5000));
  QVERIFY(sc.hasCompletedShutdown());

  // Allow detached test-delay threads to finish cleanly before temp dir cleanup
  QTest::qWait(250);

  // Verify Warning ShutdownTimeout logs were written before LogService closed
  LogRepository repo(QStringLiteral("VerifyTimeoutLogConn"));
  QVERIFY(repo.open(m_activeDbPath));
  LogFilter f;
  f.status = "Warning";
  const auto warnings = repo.queryEvents(f);
  int timeoutLogCount = 0;
  for (const auto &ev : warnings) {
    if (ev.operation == "ShutdownTimeout") {
      ++timeoutLogCount;
    }
  }
  QVERIFY(timeoutLogCount >= 2);
  repo.close();
}

void TestSafeShutdown::testUnixSignalSigtermTriggersSafeShutdown() {
  reinitEngineAndLogs(QStringLiteral("sigterm"));
  auto &sc = ShutdownController::instance();
  sc.installSignalHandlers();

  QSignalSpy doneSpy(&sc, &ShutdownController::shutdownCompleted);
  ::raise(SIGTERM);
  QVERIFY(doneSpy.wait(5000));
  QVERIFY(sc.hasCompletedShutdown());

  LogRepository repo(QStringLiteral("VerifySigtermLogConn"));
  QVERIFY(repo.open(m_activeDbPath));
  LogFilter f;
  f.category = "Session";
  const auto events = repo.queryEvents(f);
  bool foundSigtermEnd = false;
  for (const auto &ev : events) {
    if (ev.operation == "SessionEnd") {
      const QJsonObject det =
          QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson))
              .object();
      if (det.value(QStringLiteral("reason")).toString() ==
          QStringLiteral("signal_sigterm")) {
        foundSigtermEnd = true;
      }
    }
  }
  QVERIFY(foundSigtermEnd);
  repo.close();
}

void TestSafeShutdown::testModalDefaultFocusEnterEscAndTabAcrossPhases() {
  reinitEngineAndLogs(QStringLiteral("modal_focus_keys"));
  auto &ws = WorkspaceManager::instance();
  auto &ctrl = EngineController::instance();
  auto &sc = ShutdownController::instance();

  QQmlComponent mainComp(
      m_qmlEngine.get(),
      QUrl::fromLocalFile(QStringLiteral(DESK32_SOURCE_DIR "/qml/Main.qml")));
  if (mainComp.isError()) {
    qWarning() << mainComp.errors();
  }
  QVERIFY2(mainComp.status() == QQmlComponent::Ready,
           qPrintable(mainComp.errorString()));

  std::unique_ptr<QObject> mainObj(mainComp.create());
  QVERIFY(mainObj != nullptr);
  auto *win = qobject_cast<QQuickWindow *>(mainObj.get());
  QVERIFY(win != nullptr);
  const auto closeWindowGuard = qScopeGuard([&]() {
    if (win) {
      win->close();
      win = nullptr;
    }
    mainObj.reset();
    QCoreApplication::processEvents();
  });
  win->setVisibility(QWindow::Windowed);
  win->resize(1280, 720);
  win->show();
  QVERIFY(QTest::qWaitForWindowExposed(win, 3000));
  win->requestActivate();
  QCoreApplication::processEvents();

  auto *modalObj = mainObj->findChild<QObject *>(QStringLiteral("safeExitModal"));
  QVERIFY(modalObj != nullptr);
  auto *cancelBtn =
      modalObj->findChild<QObject *>(QStringLiteral("exitModalCancelBtn"));
  QVERIFY(cancelBtn != nullptr);
  auto *confirmBtn =
      modalObj->findChild<QObject *>(QStringLiteral("exitModalConfirmBtn"));
  QVERIFY(confirmBtn != nullptr);

  // 1. Phase 4 (Normal): initial focus must be Cancel, Enter does NOT exit,
  // Esc cancels, Tab -> Enter confirms.
  sc.requestShutdown(QStringLiteral("ui_button"));
  QCOMPARE(sc.phase(),
           static_cast<int>(ShutdownController::ShutdownPhase::ConfirmNormal));
  QCOMPARE(cancelBtn->property("text").toString(), QStringLiteral("CANCEL"));
  QCOMPARE(confirmBtn->property("text").toString(), QStringLiteral("CONFIRM"));
  QTRY_VERIFY_WITH_TIMEOUT(
      win->activeFocusItem() &&
          win->activeFocusItem()->objectName() ==
              QStringLiteral("exitModalCancelBtn"),
      2000);
  auto checkButtonNoElide = [](QObject *btn, QString *errOut) -> bool {
    auto *btnItem = qobject_cast<QQuickItem *>(btn);
    if (!btnItem) {
      if (errOut) {
        *errOut = QStringLiteral("Button is not a QQuickItem");
      }
      return false;
    }
    const qreal minExpected = std::max<qreal>(116.0, btnItem->implicitWidth());
    if (btnItem->width() < minExpected) {
      if (errOut) {
        *errOut = QStringLiteral("Button '%1' width %2 < expected %3")
                      .arg(btn->property("text").toString())
                      .arg(btnItem->width())
                      .arg(minExpected);
      }
      return false;
    }
    const auto children = btn->findChildren<QObject *>();
    bool checkedLabel = false;
    for (QObject *ch : children) {
      if (ch->property("truncated").isValid() &&
          ch->property("text").toString() ==
              btn->property("text").toString()) {
        if (ch->property("truncated").toBool()) {
          if (errOut) {
            *errOut = QStringLiteral("Button text truncated: ") +
                      btn->property("text").toString();
          }
          return false;
        }
        auto *lblItem = qobject_cast<QQuickItem *>(ch);
        if (!lblItem || lblItem->width() < lblItem->implicitWidth()) {
          if (errOut) {
            *errOut =
                QStringLiteral("Label narrower than implicitWidth: %1 < %2")
                    .arg(lblItem ? lblItem->width() : -1.0)
                    .arg(lblItem ? lblItem->implicitWidth() : -1.0);
          }
          return false;
        }
        checkedLabel = true;
      }
    }
    if (!checkedLabel && errOut) {
      *errOut = QStringLiteral("Matching label child not found for button: ") +
                btn->property("text").toString();
    }
    return checkedLabel;
  };
  {
    QString elideErr;
    QTRY_VERIFY2_WITH_TIMEOUT(checkButtonNoElide(cancelBtn, &elideErr),
                              qPrintable(elideErr), 2000);
    QTRY_VERIFY2_WITH_TIMEOUT(checkButtonNoElide(confirmBtn, &elideErr),
                              qPrintable(elideErr), 2000);
  }

  // Pressing Enter immediately on open must NOT start shutdown
  QTest::keyClick(win, Qt::Key_Return);
  QTRY_COMPARE_WITH_TIMEOUT(
      sc.phase(), static_cast<int>(ShutdownController::ShutdownPhase::Idle),
      1000);
  QVERIFY(!sc.isShuttingDown());

  // Re-open -> Esc cancels
  sc.requestShutdown(QStringLiteral("ui_button"));
  QTRY_VERIFY_WITH_TIMEOUT(
      win->activeFocusItem() &&
          win->activeFocusItem()->objectName() ==
              QStringLiteral("exitModalCancelBtn"),
      2000);
  QTest::keyClick(win, Qt::Key_Escape);
  QTRY_COMPARE_WITH_TIMEOUT(
      sc.phase(), static_cast<int>(ShutdownController::ShutdownPhase::Idle),
      1000);
  QVERIFY(!sc.isShuttingDown());

  // Re-open -> Tab moves focus to Confirm -> Enter confirms shutdown
  {
    QSignalSpy doneSpy(&sc, &ShutdownController::shutdownCompleted);
    sc.requestShutdown(QStringLiteral("ui_button"));
    QTRY_VERIFY_WITH_TIMEOUT(
        win->activeFocusItem() &&
            win->activeFocusItem()->objectName() ==
                QStringLiteral("exitModalCancelBtn"),
        2000);
    QTest::keyClick(win, Qt::Key_Tab);
    QTRY_VERIFY2_WITH_TIMEOUT(
        win->activeFocusItem() &&
            win->activeFocusItem()->objectName() ==
                QStringLiteral("exitModalConfirmBtn"),
        qPrintable(
            QStringLiteral("Expected exitModalConfirmBtn, got: ") +
            (win->activeFocusItem()
                 ? QStringLiteral("%1 (%2)")
                       .arg(QString::fromLatin1(
                                win->activeFocusItem()->metaObject()->className()),
                            win->activeFocusItem()->objectName())
                 : QStringLiteral("<null>"))),
        2000);
    QTest::keyClick(win, Qt::Key_Return);
    QTRY_VERIFY_WITH_TIMEOUT(sc.isShuttingDown() || sc.hasCompletedShutdown(), 2000);
    QTRY_VERIFY_WITH_TIMEOUT(doneSpy.count() >= 1, 5000);
  }

  // 2. Phase 3 (Render active): initial focus on Cancel; Enter immediately
  // cancels without aborting render; Right arrow + Space aborts & exits.
  reinitEngineAndLogs(QStringLiteral("modal_focus_render"));
  const QString wsDir = m_tempDir->path() + QStringLiteral("/ws_modal_render");
  const QString srcDir = m_tempDir->path() + QStringLiteral("/src_modal_render");
  QVERIFY(QDir().mkpath(wsDir));
  QVERIFY(QDir().mkpath(srcDir));
  const QString origWav =
      createTestWav(srcDir + QStringLiteral("/render_focus.wav"), 3.0);
  QVERIFY(!origWav.isEmpty());
  QString wsErr;
  QVERIFY2(ws.registerAndOpenWorkspace(wsDir, wsErr), qPrintable(wsErr));
  const auto imp = ws.importFile(origWav);
  QCOMPARE(static_cast<int>(imp.status), 0);
  QVERIFY(ctrl.loadTrack(QStringLiteral("A"), imp.destPath));
  ScopedRenderHoldGate renderGate(ctrl.renderEngine());
  const QString taskId = ctrl.startTrackRender(QStringLiteral("A"));
  QVERIFY(!taskId.isEmpty());
  QVERIFY(renderGate.waitUntilEntered(2000));
  QVERIFY(ctrl.isRendering());

  sc.requestShutdown(QStringLiteral("ui_button"));
  QCOMPARE(
      sc.phase(),
      static_cast<int>(ShutdownController::ShutdownPhase::ConfirmCancellable));
  QTRY_VERIFY_WITH_TIMEOUT(
      win->activeFocusItem() &&
          win->activeFocusItem()->objectName() ==
              QStringLiteral("exitModalCancelBtn"),
      2000);
  {
    QString elideErr;
    QTRY_VERIFY2_WITH_TIMEOUT(checkButtonNoElide(cancelBtn, &elideErr),
                              qPrintable(elideErr), 2000);
    QTRY_VERIFY2_WITH_TIMEOUT(checkButtonNoElide(confirmBtn, &elideErr),
                              qPrintable(elideErr), 2000);
  }
  QTest::keyClick(win, Qt::Key_Return);
  QTRY_COMPARE_WITH_TIMEOUT(
      sc.phase(), static_cast<int>(ShutdownController::ShutdownPhase::Idle),
      1000);
  QVERIFY(!sc.isShuttingDown());

  {
    QSignalSpy doneSpy(&sc, &ShutdownController::shutdownCompleted);
    sc.requestShutdown(QStringLiteral("ui_button"));
    QTRY_VERIFY_WITH_TIMEOUT(
        win->activeFocusItem() &&
            win->activeFocusItem()->objectName() ==
                QStringLiteral("exitModalCancelBtn"),
        2000);
    QTest::keyClick(win, Qt::Key_Right);
    QTRY_VERIFY_WITH_TIMEOUT(
        win->activeFocusItem() &&
            win->activeFocusItem()->objectName() ==
                QStringLiteral("exitModalConfirmBtn"),
        2000);
    QTest::keyClick(win, Qt::Key_Space);
    QTRY_VERIFY_WITH_TIMEOUT(sc.isShuttingDown() || sc.hasCompletedShutdown(), 2000);
    QTRY_VERIFY_WITH_TIMEOUT(doneSpy.count() >= 1, 5000);
  }
  renderGate.clear();

  // 3. Phase 1 (Atomic op) & Phase 6 (Extended wait): initial focus on Cancel /
  // Keep Waiting; immediate Enter cancels / keeps waiting without force-exit.
  reinitEngineAndLogs(QStringLiteral("modal_focus_atomic"));
  // Use a large hang threshold and trigger the hang prompt explicitly so slow
  // sanitizer/CI runs cannot race past WaitingForAtomic before verification.
  sc.setTimeoutsForTesting(3000, 3000, 10000);
  ws.beginSimulatedAtomicOpForTesting(QStringLiteral("Rollback"));

  sc.requestShutdown(QStringLiteral("ui_button"));
  QCOMPARE(sc.phase(),
           static_cast<int>(ShutdownController::ShutdownPhase::ConfirmAtomic));
  QTRY_VERIFY_WITH_TIMEOUT(
      win->activeFocusItem() &&
          win->activeFocusItem()->objectName() ==
              QStringLiteral("exitModalCancelBtn"),
      2000);
  {
    QString elideErr;
    QTRY_VERIFY2_WITH_TIMEOUT(checkButtonNoElide(cancelBtn, &elideErr),
                              qPrintable(elideErr), 2000);
    QTRY_VERIFY2_WITH_TIMEOUT(checkButtonNoElide(confirmBtn, &elideErr),
                              qPrintable(elideErr), 2000);
  }
  QTest::keyClick(win, Qt::Key_Return);
  QTRY_COMPARE_WITH_TIMEOUT(
      sc.phase(), static_cast<int>(ShutdownController::ShutdownPhase::Idle),
      1000);
  QVERIFY(!sc.isShuttingDown());

  sc.requestShutdown(QStringLiteral("ui_button"));
  QTRY_VERIFY_WITH_TIMEOUT(
      win->activeFocusItem() &&
          win->activeFocusItem()->objectName() ==
              QStringLiteral("exitModalCancelBtn"),
      2000);
  QTest::keyClick(win, Qt::Key_Tab);
  QTRY_VERIFY_WITH_TIMEOUT(
      win->activeFocusItem() &&
          win->activeFocusItem()->objectName() ==
              QStringLiteral("exitModalConfirmBtn"),
      2000);
  QTest::keyClick(win, Qt::Key_Return);
  QTRY_COMPARE_WITH_TIMEOUT(
      sc.phase(),
      static_cast<int>(ShutdownController::ShutdownPhase::WaitingForAtomic),
      2000);

  // Transition to Phase 6 must place default focus on Keep Waiting
  sc.triggerAtomicHangTimeoutForTesting();
  QTRY_COMPARE_WITH_TIMEOUT(
      sc.phase(),
      static_cast<int>(
          ShutdownController::ShutdownPhase::ExtremeAtomicHangPrompt),
      2000);
  QTRY_VERIFY_WITH_TIMEOUT(
      win->activeFocusItem() &&
          win->activeFocusItem()->objectName() ==
              QStringLiteral("exitModalKeepWaitingBtn"),
      2000);
  auto *keepWaitingBtn =
      modalObj->findChild<QObject *>(QStringLiteral("exitModalKeepWaitingBtn"));
  QVERIFY(keepWaitingBtn != nullptr);
  {
    QString elideErr;
    QTRY_VERIFY2_WITH_TIMEOUT(checkButtonNoElide(keepWaitingBtn, &elideErr),
                              qPrintable(elideErr), 2000);
    QTRY_VERIFY2_WITH_TIMEOUT(checkButtonNoElide(confirmBtn, &elideErr),
                              qPrintable(elideErr), 2000);
  }

  // Pressing Enter immediately in Phase 6 must Keep Waiting (NOT force-exit)
  QTest::keyClick(win, Qt::Key_Return);
  QTRY_COMPARE_WITH_TIMEOUT(
      sc.phase(),
      static_cast<int>(ShutdownController::ShutdownPhase::WaitingForAtomic),
      1000);
  QVERIFY(!sc.isShuttingDown());

  {
    QSignalSpy doneSpy(&sc, &ShutdownController::shutdownCompleted);
    ws.endSimulatedAtomicOpForTesting();
    QVERIFY(doneSpy.wait(5000));
    QVERIFY(sc.hasCompletedShutdown());
  }
}

QTEST_MAIN(TestSafeShutdown)
#include "test_safe_shutdown.moc"
