#pragma once

#include <QObject>
#include <QString>
#include <QTimer>
#include <atomic>
#include <cstdint>
#include <thread>

class QSocketNotifier;

namespace desk32::core {

/// Unified Safe Exit & Shutdown Coordinator (Spec §2–§4.1).
/// Single entry point for top-bar EXIT button, Ctrl+Q shortcut, window close
/// (onClosing), and OS signals (SIGINT / SIGTERM).
class ShutdownController : public QObject {
  Q_OBJECT

  Q_PROPERTY(int phase READ phase NOTIFY stateChanged)
  Q_PROPERTY(bool dialogOpen READ isDialogOpen NOTIFY stateChanged)
  Q_PROPERTY(bool shuttingDown READ isShuttingDown NOTIFY stateChanged)
  Q_PROPERTY(bool waitingForAtomic READ isWaitingForAtomic NOTIFY stateChanged)
  Q_PROPERTY(bool allowWindowClose READ allowWindowClose NOTIFY allowWindowCloseChanged)
  Q_PROPERTY(QString shutdownReason READ shutdownReason NOTIFY stateChanged)
  Q_PROPERTY(QString activeAtomicOperation READ activeAtomicOperation NOTIFY stateChanged)
  Q_PROPERTY(bool renderActiveAtPrompt READ renderActiveAtPrompt NOTIFY stateChanged)
  Q_PROPERTY(bool folderImportActiveAtPrompt READ folderImportActiveAtPrompt NOTIFY stateChanged)
  Q_PROPERTY(bool playbackActiveAtPrompt READ playbackActiveAtPrompt NOTIFY stateChanged)
  Q_PROPERTY(QString statusText READ statusText NOTIFY statusTextChanged)
  Q_PROPERTY(bool forceExitOptionAvailable READ isForceExitOptionAvailable NOTIFY stateChanged)

public:
  enum class ShutdownPhase : int {
    Idle = 0,
    ConfirmAtomic = 1,
    WaitingForAtomic = 2,
    ConfirmCancellable = 3,
    ConfirmNormal = 4,
    ShuttingDown = 5,
    ExtremeAtomicHangPrompt = 6,
    Completed = 7
  };
  Q_ENUM(ShutdownPhase)

  static ShutdownController &instance();

  explicit ShutdownController(QObject *parent = nullptr);
  ~ShutdownController() override;

  ShutdownController(const ShutdownController &) = delete;
  ShutdownController &operator=(const ShutdownController &) = delete;

  /// Install SIGINT/SIGTERM async-signal-safe pipe -> QSocketNotifier bridge.
  void installSignalHandlers();

  /// Single unified entry point for all exit triggers.
  Q_INVOKABLE void requestShutdown(const QString &reason = QStringLiteral("ui_button"));

  /// Confirmation dialog responses (Section 3).
  Q_INVOKABLE void confirmWaitForAtomicAndExit();
  Q_INVOKABLE void confirmAbortJobsAndExit();
  Q_INVOKABLE void confirmNormalExit();
  Q_INVOKABLE void cancelShutdownRequest();
  Q_INVOKABLE void keepWaitingAfterAtomicHang();
  Q_INVOKABLE void forceExitAfterHang();

  /// Returns true when focus is currently inside an editable text field.
  Q_INVOKABLE bool isTextInputFocused(QObject *windowObj) const;

  /// Fallback invoked on QCoreApplication::aboutToQuit if quit bypassed requestShutdown
  /// (e.g. --screenshot or --ui-prototype Escape).
  void handleAboutToQuitFallback(bool skipPersistence);

  // Property getters
  [[nodiscard]] int phase() const noexcept { return static_cast<int>(m_phase); }
  [[nodiscard]] bool isDialogOpen() const noexcept;
  [[nodiscard]] bool isShuttingDown() const noexcept {
    return m_shuttingDown.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool isWaitingForAtomic() const noexcept {
    return m_phase == ShutdownPhase::WaitingForAtomic ||
           m_phase == ShutdownPhase::ExtremeAtomicHangPrompt;
  }
  [[nodiscard]] bool allowWindowClose() const noexcept {
    return m_allowWindowClose.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool hasCompletedShutdown() const noexcept {
    return m_completed.load(std::memory_order_acquire);
  }
  [[nodiscard]] QString shutdownReason() const { return m_shutdownReason; }
  [[nodiscard]] QString activeAtomicOperation() const { return m_activeAtomicOperation; }
  [[nodiscard]] bool renderActiveAtPrompt() const noexcept { return m_renderActiveAtPrompt; }
  [[nodiscard]] bool folderImportActiveAtPrompt() const noexcept { return m_folderImportActiveAtPrompt; }
  [[nodiscard]] bool playbackActiveAtPrompt() const noexcept { return m_playbackActiveAtPrompt; }
  [[nodiscard]] QString statusText() const { return m_statusText; }
  [[nodiscard]] bool isForceExitOptionAvailable() const noexcept { return m_forceExitOptionAvailable; }

  // Testing configuration helpers
  void setTimeoutsForTesting(uint32_t audioStopMs, uint32_t workerStopMs, uint32_t atomicHangMs) noexcept;
  void triggerAtomicHangTimeoutForTesting();
  void setSkipAppQuitForTesting(bool skip) noexcept { m_skipAppQuitForTesting = skip; }
  void setSkipPersistenceForTesting(bool skip) noexcept { m_skipPersistenceForTesting = skip; }
  void resetForTesting();

signals:
  void stateChanged();
  void statusTextChanged();
  void allowWindowCloseChanged();
  void shutdownCompleted();

private slots:
  void onUnixSignalReady();
  void onAtomicOperationFinished();
  void onAtomicHangTimeout();

private:
  void setStatusText(const QString &text);
  void startShutdownSequence(const QString &reason);
  void continueAfterAudioFade(const QString &reason, uint64_t generation);
  void runWorkerTeardown(const QString &reason, uint64_t generation);
  void finishOnMainThread(uint64_t generation);

  ShutdownPhase m_phase{ShutdownPhase::Idle};
  std::atomic<bool> m_shuttingDown{false};
  std::atomic<bool> m_allowWindowClose{false};
  std::atomic<bool> m_completed{false};
  std::atomic<uint64_t> m_generation{0};

  QString m_shutdownReason;
  QString m_activeAtomicOperation;
  QString m_statusText;
  bool m_renderActiveAtPrompt{false};
  bool m_folderImportActiveAtPrompt{false};
  bool m_playbackActiveAtPrompt{false};
  bool m_forceExitOptionAvailable{false};

  uint32_t m_audioStopTimeoutMs{3000};
  uint32_t m_workerStopTimeoutMs{3000};
  uint32_t m_atomicHangThresholdMs{15000};
  bool m_skipAppQuitForTesting{false};
  bool m_skipPersistenceForTesting{false};

  QTimer *m_atomicHangTimer{nullptr};
  QSocketNotifier *m_signalNotifier{nullptr};
  bool m_signalsInstalled{false};
  std::thread m_shutdownThread;
};

} // namespace desk32::core
