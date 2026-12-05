#include "ShutdownController.hpp"

#include "core/EngineController.hpp"
#include "core/SettingsManager.hpp"
#include "core/log/LogService.hpp"
#include "engine/render/RenderEngine.hpp"
#include "engine/render/RenderSequenceManager.hpp"
#include "engine/workspace/WorkspaceManager.hpp"

#include <QCoreApplication>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSocketNotifier>
#include <QWindow>

#include <cerrno>
#include <csignal>
#include <sys/socket.h>
#include <unistd.h>

namespace desk32::core {

namespace {

int g_signalPipeFds[2] = {-1, -1};

void unixSignalHandler(int sig) {
  if (g_signalPipeFds[0] >= 0) {
    const uint8_t sigByte = static_cast<uint8_t>(sig & 0xFF);
    const ssize_t ignored = ::write(g_signalPipeFds[0], &sigByte, 1);
    (void)ignored;
  }
}

bool isSignalTriggerReason(const QString &reason) {
  return reason == QLatin1String("signal_sigint") ||
         reason == QLatin1String("signal_sigterm");
}

} // namespace

ShutdownController &ShutdownController::instance() {
  static ShutdownController s_instance;
  return s_instance;
}

ShutdownController::ShutdownController(QObject *parent) : QObject(parent) {
  m_atomicHangTimer = new QTimer(this);
  m_atomicHangTimer->setSingleShot(true);
  connect(m_atomicHangTimer, &QTimer::timeout, this,
          &ShutdownController::onAtomicHangTimeout);

  connect(&engine::workspace::WorkspaceManager::instance(),
          &engine::workspace::WorkspaceManager::atomicOperationFinished, this,
          &ShutdownController::onAtomicOperationFinished, Qt::QueuedConnection);
}

ShutdownController::~ShutdownController() {
  if (m_shutdownThread.joinable()) {
    m_shutdownThread.join();
  }
  if (m_signalNotifier) {
    m_signalNotifier->setEnabled(false);
    delete m_signalNotifier;
    m_signalNotifier = nullptr;
  }
  if (g_signalPipeFds[0] >= 0) {
    ::close(g_signalPipeFds[0]);
    g_signalPipeFds[0] = -1;
  }
  if (g_signalPipeFds[1] >= 0) {
    ::close(g_signalPipeFds[1]);
    g_signalPipeFds[1] = -1;
  }
}

void ShutdownController::installSignalHandlers() {
  if (m_signalsInstalled) {
    return;
  }
  if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0,
                   g_signalPipeFds) != 0) {
    return;
  }

  struct sigaction sa{};
  sa.sa_handler = unixSignalHandler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_RESTART;
  ::sigaction(SIGINT, &sa, nullptr);
  ::sigaction(SIGTERM, &sa, nullptr);

  m_signalNotifier =
      new QSocketNotifier(g_signalPipeFds[1], QSocketNotifier::Read, this);
  connect(m_signalNotifier, &QSocketNotifier::activated, this,
          &ShutdownController::onUnixSignalReady);
  m_signalsInstalled = true;
}

void ShutdownController::onUnixSignalReady() {
  if (m_signalNotifier) {
    m_signalNotifier->setEnabled(false);
  }
  uint8_t sigByte = 0;
  QString reason = QStringLiteral("signal_sigterm");
  while (g_signalPipeFds[1] >= 0) {
    const ssize_t n = ::read(g_signalPipeFds[1], &sigByte, 1);
    if (n <= 0) {
      break;
    }
    if (static_cast<int>(sigByte) == SIGINT) {
      reason = QStringLiteral("signal_sigint");
    } else if (static_cast<int>(sigByte) == SIGTERM) {
      reason = QStringLiteral("signal_sigterm");
    }
  }
  if (m_signalNotifier) {
    m_signalNotifier->setEnabled(true);
  }
  requestShutdown(reason);
}

bool ShutdownController::isDialogOpen() const noexcept {
  return m_phase == ShutdownPhase::ConfirmAtomic ||
         m_phase == ShutdownPhase::ConfirmCancellable ||
         m_phase == ShutdownPhase::ConfirmNormal ||
         m_phase == ShutdownPhase::ExtremeAtomicHangPrompt;
}

bool ShutdownController::isTextInputFocused(QObject *windowObj) const {
  auto *win = qobject_cast<QQuickWindow *>(windowObj);
  if (!win) {
    return false;
  }
  QQuickItem *focusItem = win->activeFocusItem();
  if (!focusItem) {
    return false;
  }
  if (focusItem->inherits("QQuickTextInput") ||
      focusItem->inherits("QQuickTextEdit")) {
    const QVariant ro = focusItem->property("readOnly");
    return !ro.isValid() || !ro.toBool();
  }
  return false;
}

void ShutdownController::setStatusText(const QString &text) {
  if (m_statusText != text) {
    m_statusText = text;
    emit statusTextChanged();
  }
}

void ShutdownController::requestShutdown(const QString &reason) {
  // Guard against re-entrancy / double-press / duplicate dialog
  if (m_shuttingDown.load(std::memory_order_acquire) ||
      m_phase != ShutdownPhase::Idle) {
    return;
  }

  const QString effectiveReason =
      reason.trimmed().isEmpty() ? QStringLiteral("ui_button") : reason.trimmed();
  m_shutdownReason = effectiveReason;

  auto &ws = engine::workspace::WorkspaceManager::instance();
  auto &render = engine::render::RenderEngine::instance();
  auto &ctrl = EngineController::instance();

  // OS signals (SIGINT / SIGTERM) proceed without blocking on a mouse-click
  // prompt, while still protecting in-flight atomic workspace operations.
  if (isSignalTriggerReason(effectiveReason)) {
    if (ws.isAtomicOperationInProgress()) {
      m_activeAtomicOperation = ws.activeAtomicOperationName();
      m_phase = ShutdownPhase::WaitingForAtomic;
      m_forceExitOptionAvailable = false;
      setStatusText(tr("Waiting for workspace operation to complete..."));
      m_atomicHangTimer->start(static_cast<int>(m_atomicHangThresholdMs));
      emit stateChanged();
      return;
    }
    render.cancelAllRenders();
    ws.cancelFolderImport();
    startShutdownSequence(effectiveReason);
    return;
  }

  // Section 3 State 1: Atomic Workspace Operation in progress (no force-abort)
  if (ws.isAtomicOperationInProgress()) {
    m_activeAtomicOperation = ws.activeAtomicOperationName();
    m_renderActiveAtPrompt = false;
    m_folderImportActiveAtPrompt = false;
    m_playbackActiveAtPrompt = false;
    m_forceExitOptionAvailable = false;
    m_phase = ShutdownPhase::ConfirmAtomic;
    emit stateChanged();
    return;
  }

  // Section 3 State 2: Cancellable write jobs (Render or Folder Import)
  const bool renderActive =
      ctrl.isRendering() || render.queuedTasksCount() > 0;
  const bool importActive = ws.isFolderImportInProgress();
  if (renderActive || importActive) {
    m_activeAtomicOperation.clear();
    m_renderActiveAtPrompt = renderActive;
    m_folderImportActiveAtPrompt = importActive;
    m_playbackActiveAtPrompt = false;
    m_forceExitOptionAvailable = false;
    m_phase = ShutdownPhase::ConfirmCancellable;
    emit stateChanged();
    return;
  }

  // Section 3 State 3: Playing or Normal Idle
  m_activeAtomicOperation.clear();
  m_renderActiveAtPrompt = false;
  m_folderImportActiveAtPrompt = false;
  m_playbackActiveAtPrompt = ctrl.isAnyDeckPlaying();
  m_forceExitOptionAvailable = false;
  m_phase = ShutdownPhase::ConfirmNormal;
  emit stateChanged();
}

void ShutdownController::confirmWaitForAtomicAndExit() {
  if (m_phase != ShutdownPhase::ConfirmAtomic ||
      m_shuttingDown.load(std::memory_order_acquire)) {
    return;
  }

  auto &ws = engine::workspace::WorkspaceManager::instance();
  if (!ws.isAtomicOperationInProgress()) {
    startShutdownSequence(m_shutdownReason);
    return;
  }

  m_phase = ShutdownPhase::WaitingForAtomic;
  m_forceExitOptionAvailable = false;
  setStatusText(tr("Waiting for workspace operation to complete..."));
  m_atomicHangTimer->start(static_cast<int>(m_atomicHangThresholdMs));
  emit stateChanged();
}

void ShutdownController::onAtomicOperationFinished() {
  if (m_phase != ShutdownPhase::WaitingForAtomic &&
      m_phase != ShutdownPhase::ExtremeAtomicHangPrompt) {
    return;
  }
  if (engine::workspace::WorkspaceManager::instance()
          .isAtomicOperationInProgress()) {
    return;
  }
  m_atomicHangTimer->stop();
  m_forceExitOptionAvailable = false;
  startShutdownSequence(m_shutdownReason);
}

void ShutdownController::onAtomicHangTimeout() {
  if (m_phase != ShutdownPhase::WaitingForAtomic) {
    return;
  }
  if (!engine::workspace::WorkspaceManager::instance()
           .isAtomicOperationInProgress()) {
    onAtomicOperationFinished();
    return;
  }
  m_forceExitOptionAvailable = true;
  m_phase = ShutdownPhase::ExtremeAtomicHangPrompt;
  setStatusText(
      tr("Workspace operation is taking longer than expected."));
  emit stateChanged();
}

void ShutdownController::keepWaitingAfterAtomicHang() {
  if (m_phase != ShutdownPhase::ExtremeAtomicHangPrompt) {
    return;
  }
  if (!engine::workspace::WorkspaceManager::instance()
           .isAtomicOperationInProgress()) {
    onAtomicOperationFinished();
    return;
  }
  m_forceExitOptionAvailable = false;
  m_phase = ShutdownPhase::WaitingForAtomic;
  setStatusText(tr("Waiting for workspace operation to complete..."));
  m_atomicHangTimer->start(static_cast<int>(m_atomicHangThresholdMs));
  emit stateChanged();
}

void ShutdownController::forceExitAfterHang() {
  if (m_phase != ShutdownPhase::ExtremeAtomicHangPrompt) {
    return;
  }
  m_atomicHangTimer->stop();
  if (m_shuttingDown.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  m_phase = ShutdownPhase::ShuttingDown;
  setStatusText(tr("Forcing exit..."));
  emit stateChanged();

  auto &ctrl = EngineController::instance();
  ctrl.stopTimersForShutdown();
  ctrl.beginAudioFadeOutForShutdown();
  ctrl.stopAllDecksForShutdown(QStringLiteral("force_exit_hang"));
  engine::workspace::WorkspaceManager::instance().stopWatcherForShutdown();
  engine::workspace::WorkspaceManager::instance().closeWorkspaceForShutdown();

  log::LogService::instance().log(
      QStringLiteral("Session"), QStringLiteral("ForceExit"),
      QStringLiteral("Warning"),
      QStringLiteral("User selected force exit after extended workspace operation wait."),
      QStringLiteral("System"), QStringLiteral("Desk32"));
  ctrl.recordSessionEnd(QStringLiteral("force_exit_hang"));
  log::LogService::instance().flush();
  log::LogService::instance().stop();

  m_completed.store(true, std::memory_order_release);
  m_phase = ShutdownPhase::Completed;
  m_allowWindowClose.store(true, std::memory_order_release);
  emit allowWindowCloseChanged();
  emit stateChanged();
  emit shutdownCompleted();

  if (!m_skipAppQuitForTesting && QCoreApplication::instance()) {
    for (QWindow *w : QGuiApplication::topLevelWindows()) {
      if (w) {
        w->close();
      }
    }
    QCoreApplication::quit();
  }
}

void ShutdownController::confirmAbortJobsAndExit() {
  if (m_phase != ShutdownPhase::ConfirmCancellable ||
      m_shuttingDown.load(std::memory_order_acquire)) {
    return;
  }
  engine::render::RenderEngine::instance().cancelAllRenders();
  engine::workspace::WorkspaceManager::instance().cancelFolderImport();
  startShutdownSequence(m_shutdownReason);
}

void ShutdownController::confirmNormalExit() {
  if (m_phase != ShutdownPhase::ConfirmNormal ||
      m_shuttingDown.load(std::memory_order_acquire)) {
    return;
  }
  startShutdownSequence(m_shutdownReason);
}

void ShutdownController::cancelShutdownRequest() {
  if (m_shuttingDown.load(std::memory_order_acquire)) {
    return;
  }
  if (m_phase == ShutdownPhase::Idle ||
      m_phase == ShutdownPhase::ShuttingDown ||
      m_phase == ShutdownPhase::Completed) {
    return;
  }
  m_atomicHangTimer->stop();
  m_phase = ShutdownPhase::Idle;
  m_shutdownReason.clear();
  m_activeAtomicOperation.clear();
  m_renderActiveAtPrompt = false;
  m_folderImportActiveAtPrompt = false;
  m_playbackActiveAtPrompt = false;
  m_forceExitOptionAvailable = false;
  setStatusText(QString());
  emit stateChanged();
}

void ShutdownController::startShutdownSequence(const QString &reason) {
  // Step 1: Re-entrancy lock & ShuttingDown state transition
  if (m_shuttingDown.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  const uint64_t gen = m_generation.load(std::memory_order_acquire);
  m_atomicHangTimer->stop();
  m_phase = ShutdownPhase::ShuttingDown;
  setStatusText(tr("Shutting down..."));
  emit stateChanged();

  auto &ctrl = EngineController::instance();
  ctrl.stopTimersForShutdown();

  // Step 2: RT-safe audio fade-out mute & safe External Insert disconnect
  const bool needFadeDelay =
      ctrl.isAnyDeckPlaying() && ctrl.isAudioOutputRunningLive();
  ctrl.beginAudioFadeOutForShutdown();

  if (needFadeDelay && QCoreApplication::instance()) {
    QTimer::singleShot(25, this, [this, reason, gen]() {
      continueAfterAudioFade(reason, gen);
    });
  } else {
    continueAfterAudioFade(reason, gen);
  }
}

void ShutdownController::continueAfterAudioFade(const QString &reason,
                                                uint64_t generation) {
  if (generation != m_generation.load(std::memory_order_acquire)) {
    return;
  }
  auto &ctrl = EngineController::instance();
  ctrl.stopAllDecksForShutdown(QStringLiteral("app_shutdown"));

  // Stop QFileSystemWatcher / inotify on the main thread before joining workers
  engine::workspace::WorkspaceManager::instance().stopWatcherForShutdown();

  if (m_shutdownThread.joinable()) {
    m_shutdownThread.join();
  }
  m_shutdownThread = std::thread(
      [this, reason, generation]() { runWorkerTeardown(reason, generation); });
}

void ShutdownController::runWorkerTeardown(const QString &reason,
                                           uint64_t generation) {
  auto &ctrl = EngineController::instance();
  auto &ws = engine::workspace::WorkspaceManager::instance();
  auto &render = engine::render::RenderEngine::instance();
  auto &logSvc = log::LogService::instance();

  // Step 3: Stop & close PipeWire / JACK audio output (3s timeout defense)
  QString backendName;
  if (!ctrl.shutdownAudioOutputWithTimeout(m_audioStopTimeoutMs, &backendName)) {
    QJsonObject det;
    det.insert(QStringLiteral("subsystem"), QStringLiteral("AudioOutput"));
    det.insert(QStringLiteral("backend"), backendName);
    det.insert(QStringLiteral("timeout_ms"),
               static_cast<int>(m_audioStopTimeoutMs));
    logSvc.log(QStringLiteral("AudioEngine"), QStringLiteral("ShutdownTimeout"),
               QStringLiteral("Warning"),
               QString("Audio output (%1) stop timed out after %2 ms during shutdown; continuing.")
                   .arg(backendName)
                   .arg(m_audioStopTimeoutMs),
               QStringLiteral("System"), backendName,
               QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)));
  }

  // Step 4: Cooperative cancel & join worker threads (3s timeout defense for
  // Render / Decoder / Waveform; atomic workspace ops are never aborted early)
  if (!render.stopWithTimeout(m_workerStopTimeoutMs)) {
    QJsonObject det;
    det.insert(QStringLiteral("subsystem"), QStringLiteral("RenderWorker"));
    det.insert(QStringLiteral("timeout_ms"),
               static_cast<int>(m_workerStopTimeoutMs));
    logSvc.log(QStringLiteral("Render"), QStringLiteral("ShutdownTimeout"),
               QStringLiteral("Warning"),
               QString("Render worker thread stop timed out after %1 ms during shutdown; continuing.")
                   .arg(m_workerStopTimeoutMs),
               QStringLiteral("System"), QStringLiteral("RenderEngine"),
               QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)));
  }

  QStringList timedOutWorkers;
  ctrl.stopBackgroundWorkersWithTimeout(m_workerStopTimeoutMs, &timedOutWorkers);
  for (const QString &workerName : timedOutWorkers) {
    QJsonObject det;
    det.insert(QStringLiteral("subsystem"), workerName);
    det.insert(QStringLiteral("timeout_ms"),
               static_cast<int>(m_workerStopTimeoutMs));
    logSvc.log(QStringLiteral("AudioEngine"), QStringLiteral("ShutdownTimeout"),
               QStringLiteral("Warning"),
               QString("Worker thread '%1' stop timed out after %2 ms during shutdown; continuing.")
                   .arg(workerName)
                   .arg(m_workerStopTimeoutMs),
               QStringLiteral("System"), workerName,
               QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)));
  }

  ws.cancelFolderImport();
  ws.stopWorkerThreadForShutdown();

  // Step 5: Atomic settings & session save + release workspace exclusive lock
  if (!m_skipPersistenceForTesting) {
    if (SettingsManager::instance().isLoaded()) {
      SettingsManager::instance().save();
    }
    ctrl.saveSessionState();
  }
  engine::render::RenderSequenceManager::instance().close();
  ws.closeWorkspaceForShutdown();

  // Step 6: Log SessionEnd, flush SQLite queue, close & join LogWorkerThread
  ctrl.recordSessionEnd(reason);
  logSvc.flush();
  logSvc.stop();

  // Step 7: Dispatch final resource destruction & application exit to main thread
  if (QCoreApplication::instance()) {
    QMetaObject::invokeMethod(
        this, [this, generation]() { finishOnMainThread(generation); },
        Qt::QueuedConnection);
  } else {
    finishOnMainThread(generation);
  }
}

void ShutdownController::finishOnMainThread(uint64_t generation) {
  if (generation != m_generation.load(std::memory_order_acquire)) {
    return;
  }
  if (m_shutdownThread.joinable()) {
    m_shutdownThread.join();
  }

  EngineController::instance().destroyManagedResourcesForShutdown();

  m_completed.store(true, std::memory_order_release);
  m_phase = ShutdownPhase::Completed;
  setStatusText(QString());
  m_allowWindowClose.store(true, std::memory_order_release);
  emit allowWindowCloseChanged();
  emit stateChanged();
  emit shutdownCompleted();

  if (!m_skipAppQuitForTesting && QCoreApplication::instance()) {
    for (QWindow *w : QGuiApplication::topLevelWindows()) {
      if (w) {
        w->close();
      }
    }
    QCoreApplication::quit();
  }
}

void ShutdownController::handleAboutToQuitFallback(bool skipPersistence) {
  if (m_completed.load(std::memory_order_acquire)) {
    return;
  }
  if (m_shutdownThread.joinable()) {
    m_shutdownThread.join();
  }
  auto &ctrl = EngineController::instance();
  ctrl.stopTimersForShutdown();
  ctrl.beginAudioFadeOutForShutdown();
  ctrl.stopAllDecksForShutdown(QStringLiteral("normal_quit"));
  if (!skipPersistence) {
    if (SettingsManager::instance().isLoaded()) {
      SettingsManager::instance().save();
    }
    ctrl.saveSessionState();
  }
  engine::render::RenderEngine::instance().stop();
  engine::render::RenderSequenceManager::instance().close();
  engine::workspace::WorkspaceManager::instance().stopWatcherForShutdown();
  engine::workspace::WorkspaceManager::instance().stopWorkerThreadForShutdown();
  engine::workspace::WorkspaceManager::instance().closeWorkspaceForShutdown();
  ctrl.recordSessionEnd(QStringLiteral("normal_quit"));
  log::LogService::instance().flush();
  log::LogService::instance().stop();
  ctrl.destroyManagedResourcesForShutdown();
  m_completed.store(true, std::memory_order_release);
}

void ShutdownController::setTimeoutsForTesting(uint32_t audioStopMs,
                                               uint32_t workerStopMs,
                                               uint32_t atomicHangMs) noexcept {
  m_audioStopTimeoutMs = audioStopMs;
  m_workerStopTimeoutMs = workerStopMs;
  m_atomicHangThresholdMs = atomicHangMs;
}

void ShutdownController::triggerAtomicHangTimeoutForTesting() {
  if (m_atomicHangTimer) {
    m_atomicHangTimer->stop();
  }
  onAtomicHangTimeout();
}

void ShutdownController::resetForTesting() {
  m_generation.fetch_add(1, std::memory_order_acq_rel);
  if (m_shutdownThread.joinable()) {
    m_shutdownThread.join();
  }
  if (QCoreApplication::instance()) {
    QCoreApplication::sendPostedEvents(this, QEvent::MetaCall);
  }
  m_atomicHangTimer->stop();
  m_shuttingDown.store(false, std::memory_order_release);
  m_allowWindowClose.store(false, std::memory_order_release);
  m_completed.store(false, std::memory_order_release);
  m_phase = ShutdownPhase::Idle;
  m_shutdownReason.clear();
  m_activeAtomicOperation.clear();
  m_statusText.clear();
  m_renderActiveAtPrompt = false;
  m_folderImportActiveAtPrompt = false;
  m_playbackActiveAtPrompt = false;
  m_forceExitOptionAvailable = false;
  m_audioStopTimeoutMs = 3000;
  m_workerStopTimeoutMs = 3000;
  m_atomicHangThresholdMs = 15000;
  m_skipAppQuitForTesting = false;
  m_skipPersistenceForTesting = false;
  emit allowWindowCloseChanged();
  emit statusTextChanged();
  emit stateChanged();
}

} // namespace desk32::core
