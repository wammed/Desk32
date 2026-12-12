#include "EngineController.hpp"
#include "core/SettingsManager.hpp"
#include "core/log/LogErrorCodes.hpp"
#include "engine/backend/PipeWireAudioOutput.hpp"
#include "engine/decoder/FfmpegLogBridge.hpp"
#include "engine/workspace/WorkspaceManager.hpp"
#include "git_version.hpp"
#include <QClipboard>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTimer>
#include <QUrl>
#include <QUuid>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <future>
#include <sys/stat.h>
#include <unistd.h>

namespace desk32::core {

namespace {

QString stripTrailingSlashes(const QString &path) {
  QString out = path;
  while (out.size() > 1 && out.endsWith(QLatin1Char('/'))) {
    out.chop(1);
  }
  return out;
}

bool detectSymlinkOnLoadPath(const QString &rawPath,
                             QString *outSymlinkPath = nullptr,
                             QString *outSymlinkTarget = nullptr) {
  if (rawPath.isEmpty()) {
    return false;
  }
  const QString probe = stripTrailingSlashes(rawPath);
  const QByteArray enc = QFile::encodeName(probe);
  struct stat st{};
  if (::lstat(enc.constData(), &st) == 0 && S_ISLNK(st.st_mode)) {
    if (outSymlinkPath) {
      *outSymlinkPath = probe;
    }
    if (outSymlinkTarget) {
      *outSymlinkTarget = QFileInfo(probe).symLinkTarget();
    }
    return true;
  }
  const QFileInfo fi(probe);
  if (fi.isSymLink()) {
    if (outSymlinkPath) {
      *outSymlinkPath = probe;
    }
    if (outSymlinkTarget) {
      *outSymlinkTarget = fi.symLinkTarget();
    }
    return true;
  }

  // If the path resides under the currently open workspace, verify every
  // segment inside the workspace root so symlinked intermediate directories
  // cannot bypass containment.
  auto &wsMgr = engine::workspace::WorkspaceManager::instance();
  if (wsMgr.hasOpenWorkspace()) {
    const QString wsRoot =
        stripTrailingSlashes(QDir::cleanPath(wsMgr.openWorkspacePath()));
    const QString cleanedAbs = stripTrailingSlashes(
        QDir::cleanPath(QFileInfo(probe).absoluteFilePath()));
    if (!wsRoot.isEmpty() &&
        cleanedAbs.startsWith(wsRoot + QStringLiteral("/"))) {
      const QString rel = cleanedAbs.mid(wsRoot.size() + 1);
      const QStringList segments =
          rel.split(QLatin1Char('/'), Qt::SkipEmptyParts);
      QString cur = wsRoot;
      for (const QString &seg : segments) {
        cur += QStringLiteral("/") + seg;
        const QByteArray segEnc = QFile::encodeName(cur);
        struct stat segSt{};
        if (::lstat(segEnc.constData(), &segSt) == 0 &&
            S_ISLNK(segSt.st_mode)) {
          if (outSymlinkPath) {
            *outSymlinkPath = cur;
          }
          if (outSymlinkTarget) {
            *outSymlinkTarget = QFileInfo(cur).symLinkTarget();
          }
          return true;
        }
      }
    }
  }
  return false;
}

bool parsePresetFilterType(const QJsonValue &val, BiquadFilterType &outType,
                           QString &outRawLabel) {
  if (val.isUndefined() || val.isNull()) {
    outType = BiquadFilterType::Peak;
    return true;
  }
  if (val.isDouble()) {
    const double d = val.toDouble();
    const int code = static_cast<int>(std::llround(d));
    if (std::abs(d - static_cast<double>(code)) > 1e-6 || code < 0 ||
        code > 5) {
      outRawLabel = QString::number(d);
      return false;
    }
    outType = static_cast<BiquadFilterType>(code);
    return true;
  }
  if (val.isString()) {
    const QString s = val.toString().trimmed().toLower();
    if (s == QLatin1String("peak") || s == QLatin1String("pk") ||
        s == QLatin1String("bell") || s == QLatin1String("peaking")) {
      outType = BiquadFilterType::Peak;
      return true;
    }
    if (s == QLatin1String("lowshelf") || s == QLatin1String("low_shelf") ||
        s == QLatin1String("ls") || s == QLatin1String("lsc")) {
      outType = BiquadFilterType::LowShelf;
      return true;
    }
    if (s == QLatin1String("highshelf") || s == QLatin1String("high_shelf") ||
        s == QLatin1String("hs") || s == QLatin1String("hsc")) {
      outType = BiquadFilterType::HighShelf;
      return true;
    }
    if (s == QLatin1String("lowpass") || s == QLatin1String("low_pass") ||
        s == QLatin1String("lp") || s == QLatin1String("lpf")) {
      outType = BiquadFilterType::LowPass;
      return true;
    }
    if (s == QLatin1String("highpass") || s == QLatin1String("high_pass") ||
        s == QLatin1String("hp") || s == QLatin1String("hpf")) {
      outType = BiquadFilterType::HighPass;
      return true;
    }
    if (s == QLatin1String("notch") || s == QLatin1String("no")) {
      outType = BiquadFilterType::Notch;
      return true;
    }
    outRawLabel = val.toString();
    return false;
  }
  outRawLabel = QStringLiteral("<invalid>");
  return false;
}

double extractPresetPreampDb(const QJsonObject &obj) {
  double raw = 0.0;
  if (obj.contains(QStringLiteral("preamp_db"))) {
    raw = obj.value(QStringLiteral("preamp_db")).toDouble(0.0);
  } else if (obj.contains(QStringLiteral("preampDb"))) {
    raw = obj.value(QStringLiteral("preampDb")).toDouble(0.0);
  } else if (obj.contains(QStringLiteral("preamp"))) {
    raw = obj.value(QStringLiteral("preamp")).toDouble(0.0);
  }
  const double clamped = std::clamp(raw, -24.0, 24.0);
  return (std::abs(clamped) <= 1e-9) ? 0.0 : clamped;
}

void parsePresetChannelBands(const QJsonArray &arr, const QString &chLabel,
                             std::vector<ParametricEQ::BandConfig> &out,
                             QStringList &unsupportedOut) {
  out.clear();
  if (arr.isEmpty()) {
    return;
  }
  for (int i = 0; i < arr.size(); ++i) {
    const QJsonObject bo = arr[i].toObject();
    const int idx = bo.contains(QStringLiteral("index"))
                        ? bo[QStringLiteral("index")].toInt(i)
                        : i;
    if (idx < 0) {
      continue;
    }
    if (static_cast<size_t>(idx) >= out.size()) {
      const size_t oldSz = out.size();
      out.resize(static_cast<size_t>(idx) + 1);
      for (size_t k = oldSz; k < out.size(); ++k) {
        out[k].enabled = false;
        out[k].gainDb = 0.0;
      }
    }
    auto &cfg = out[static_cast<size_t>(idx)];
    BiquadFilterType parsedType = BiquadFilterType::Peak;
    QString rawTypeLabel;
    if (!parsePresetFilterType(bo.value(QStringLiteral("type")), parsedType,
                               rawTypeLabel)) {
      cfg.enabled = false;
      cfg.gainDb = 0.0;
      cfg.type = BiquadFilterType::Peak;
      unsupportedOut.append(
          QStringLiteral("%1[%2]:%3").arg(chLabel).arg(idx).arg(rawTypeLabel));
      continue;
    }
    cfg.frequency = bo.value(QStringLiteral("frequency")).toDouble(1000.0);
    cfg.gainDb = bo.contains(QStringLiteral("gain_db"))
                     ? bo.value(QStringLiteral("gain_db")).toDouble(0.0)
                     : bo.value(QStringLiteral("gainDb")).toDouble(0.0);
    cfg.Q = bo.contains(QStringLiteral("q"))
                ? bo.value(QStringLiteral("q")).toDouble(1.0)
                : bo.value(QStringLiteral("Q")).toDouble(1.0);
    cfg.type = parsedType;
    cfg.enabled = bo.contains(QStringLiteral("enabled"))
                      ? bo.value(QStringLiteral("enabled")).toBool(true)
                      : true;
  }
}

} // namespace

EngineController &EngineController::instance() {
  static EngineController s_instance;
  return s_instance;
}

EngineController::EngineController(QObject *parent)
    : QObject(parent),
      m_presetManager(engine::preset::PresetManager::instance()),
      m_renderEngine(engine::render::RenderEngine::instance()) {
  connect(&m_renderEngine, &engine::render::RenderEngine::renderTaskStarted,
          this,
          [this](const QString &id, const QString &name, int totalTracks) {
            emit renderStateChanged();
            emit renderTaskStarted(id, name, totalTracks);
          });
  connect(&m_renderEngine, &engine::render::RenderEngine::renderProgressUpdated,
          this, [this]() { emit renderStateChanged(); });
  connect(&m_renderEngine, &engine::render::RenderEngine::renderTaskFinished,
          this,
          [this](const QString &id, int status, const QString &outDir,
                 const QString &err) {
            emit renderStateChanged();
            emit renderTaskFinished(id, status, outDir, err);
          });

  auto &wsMgr = engine::workspace::WorkspaceManager::instance();
  connect(&wsMgr, &engine::workspace::WorkspaceManager::workspaceStateChanged,
          this, [this]() {
            m_renderEngine.setWorkspacePath(
                engine::workspace::WorkspaceManager::instance()
                    .openWorkspacePath());
            emit deckStateChanged(QStringLiteral("ALL"));
          });
  connect(&wsMgr,
          &engine::workspace::WorkspaceManager::workspaceContentsChanged, this,
          [this]() { emit deckStateChanged(QStringLiteral("ALL")); });
}

EngineController::~EngineController() {
  stopTimersForShutdown();
  m_waveformExtractor.reset();
  m_levelMatchCancel.store(true, std::memory_order_release);
  if (m_levelMatchThread.joinable()) {
    m_levelMatchThread.join();
  }
  if (m_audioOutput) {
    m_audioOutput->stop();
  }
}

bool EngineController::initialize(bool offlineMode) {
  engine::decoder::installFfmpegLogBridge();
  engine::backend::PipeWireAudioOutput::setStreamErrorCallback([](const char *err) {
    if (!err || err[0] == '\0') {
      return;
    }
    log::LogEvent ev = log::LogEvent::create(
        log::LogLevel::Error,
        "AudioBackend",
        std::string("PipeWire stream error: ") + err,
        "{}",
        "PipeWireStream",
        "Device",
        "PipeWire",
        log::ErrorCode::PipeWireStreamError);
    log::LogService::instance().postRealtimeLog(ev);
  });

  m_offlineMode = offlineMode;
  m_sessionStartRecorded = false;
  m_sessionEndRecorded = false;
  m_hasDetachedDecoder.store(false, std::memory_order_release);
  m_hasDetachedWaveform.store(false, std::memory_order_release);
  stopTimersForShutdown();
  // Reset bypass states to defaults matching node construction
  m_peqBypassed.store(true, std::memory_order_relaxed);
  m_peqGlobalBypass.store(false, std::memory_order_relaxed);
  m_geqBypassed.store(true, std::memory_order_relaxed);
  m_geqGlobalBypass.store(false, std::memory_order_relaxed);
  m_filterBypassed.store(true, std::memory_order_relaxed);
  m_compBypassed.store(true, std::memory_order_relaxed);
  m_insertBypassed.store(true, std::memory_order_relaxed);
  m_limiterBypassed.store(true, std::memory_order_relaxed);
  m_reverbBypassed.store(true, std::memory_order_relaxed);
  m_listeningCorrectionBypassed.store(false, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
    m_presetStateTracker.resetToUnity();
    m_lastDspPresetReport = engine::preset::PresetValidationReport{};
  }
  m_globalDspBypass.store(false, std::memory_order_relaxed);
  m_globalBypassDesynced.store(false, std::memory_order_relaxed);
  m_directModeEnabled.store(false, std::memory_order_relaxed);
  m_lastLoggedBitPerfectModeState = -1;
  m_fixedGraphSampleRate.store(48000.0, std::memory_order_relaxed);
  m_externalInsertPosition.store(4, std::memory_order_relaxed);
  for (uint8_t k = 0; k < 7; ++k) {
    m_masterNodeIndices[k].store(k, std::memory_order_relaxed);
  }
  m_syncMasterDspToRender.store(true, std::memory_order_relaxed);
  m_renderIncludePeq.store(true, std::memory_order_relaxed);
  m_renderIncludeGeq.store(true, std::memory_order_relaxed);
  m_renderIncludeFilter.store(true, std::memory_order_relaxed);
  m_renderIncludeCompressor.store(true, std::memory_order_relaxed);
  m_renderIncludeReverb.store(true, std::memory_order_relaxed);
  m_renderIncludeLimiter.store(true, std::memory_order_relaxed);
  for (size_t k = 0; k < 7; ++k) {
    m_dspInputTrimDb[k].store(0.0, std::memory_order_relaxed);
    m_dspOutputTrimDb[k].store(0.0, std::memory_order_relaxed);
  }
  {
    std::lock_guard<std::mutex> lock(m_presetReportMutex);
    m_lastPresetImportReport.clear();
  }

  // 1. Initialize 4-Deck Manager & Background Waveform Extractor
  m_waveformExtractor = std::make_unique<engine::audio::WaveformExtractor>();
  m_waveformExtractor->setReadyCallback(
      [this](const std::string &canonPath, bool ok) {
        if (!ok)
          return;
        const QString readyPath = QString::fromStdString(canonPath);
        QMetaObject::invokeMethod(
            this,
            [this, readyPath]() {
              if (!m_deckManager)
                return;
              std::error_code ec;
              for (char cid : {'A', 'B', 'C', 'D'}) {
                if (const auto *d = m_deckManager->deck(cid)) {
                  if (!d->isOpen() || d->trackInfo().path.empty())
                    continue;
                  const std::string &tp = d->trackInfo().path;
                  QString deckCanon;
                  if (tp.rfind("synthetic://", 0) == 0) {
                    deckCanon = QString::fromStdString(tp);
                  } else {
                    const auto cp = std::filesystem::weakly_canonical(tp, ec);
                    deckCanon = ec ? QString::fromStdString(tp)
                                   : QString::fromStdString(cp.string());
                  }
                  if (deckCanon == readyPath) {
                    emit deckWaveformReady(QString(cid));
                  }
                }
              }
              emit waveformCacheChanged();
            },
            Qt::QueuedConnection);
      });
  m_deckManager = std::make_unique<engine::deck::DeckManager>(48000.0);

  for (char cid : {'A', 'B', 'C', 'D'}) {
    if (auto *d = m_deckManager->deck(cid)) {
      d->setErrorLogCallback([this, cid](const std::string &act, int32_t code,
                                         const std::string &target,
                                         const std::string &msg) {
        log::LogService::instance().log(
            QStringLiteral("Deck"), QString::fromStdString(act),
            QStringLiteral("Warning"), QString::fromStdString(msg),
            QStringLiteral("AudioFile"), QString::fromStdString(target),
            QStringLiteral("{}"), QString(), QString(), code, 0.0);
        emit deckStateChanged(QString(cid));
        emit diagnosticsChanged();
      });
      d->setFolderSessionEndCallback(
          [this](const engine::deck::FolderSessionEndEvent &ev) {
            const QString deckStr(ev.deckId);
            const QString reasonStr = QString::fromStdString(ev.reason);
            const QString folderPath = QString::fromStdString(ev.folderPath);
            const QString trackPath =
                QString::fromStdString(ev.currentTrackPath);
            const bool isNormalEnd =
                (ev.reason == "end_of_folder" || ev.reason == "user_stop" ||
                 ev.reason == "deck_locked" ||
                 ev.reason == "comparative_switch" ||
                 ev.reason == "track_replaced" ||
                 ev.reason == "new_folder_session" ||
                 ev.reason == "track_closed" || ev.reason == "app_shutdown");
            const QString statusStr =
                (ev.errorCode != 0) ? QStringLiteral("Failed")
                                    : (isNormalEnd ? QStringLiteral("Info")
                                                   : QStringLiteral("Warning"));

            QJsonObject det;
            det.insert(QStringLiteral("session_id"),
                       log::LogService::instance().sessionId());
            det.insert(QStringLiteral("folder_session_id"),
                       static_cast<qint64>(ev.folderSessionId));
            det.insert(QStringLiteral("deck"), deckStr);
            det.insert(QStringLiteral("folder_path"), folderPath);
            det.insert(QStringLiteral("reason"), reasonStr);
            det.insert(QStringLiteral("track_index"),
                       static_cast<int>(ev.trackIndex));
            det.insert(QStringLiteral("track_count"),
                       static_cast<int>(ev.totalTracks));
            det.insert(QStringLiteral("track_path"), trackPath);
            if (!ev.detail.empty()) {
              det.insert(QStringLiteral("detail"),
                         QString::fromStdString(ev.detail));
            }

            log::LogService::instance().log(
                QStringLiteral("FolderSession"), QStringLiteral("EndSession"),
                statusStr,
                QString(
                    "Folder session ended in Deck %1 (reason: %2, track %3/%4)")
                    .arg(deckStr, reasonStr)
                    .arg(ev.totalTracks > 0 ? ev.trackIndex + 1 : 0)
                    .arg(ev.totalTracks),
                QStringLiteral("Folder"),
                folderPath.isEmpty() ? deckStr : folderPath,
                QString::fromUtf8(
                    QJsonDocument(det).toJson(QJsonDocument::Compact)),
                QString(), QString(), ev.errorCode, 0.0);
            if ((ev.errorCode == log::ErrorCode::TrackAacCodecRejected ||
                 ev.errorCode == log::ErrorCode::TrackWmaCodecRejected ||
                 ev.errorCode == log::ErrorCode::TrackDsdCodecRejected) &&
                ev.reason != "open_initial_failed") {
              const QString trackName = trackPath.isEmpty()
                                            ? QFileInfo(folderPath).fileName()
                                            : QFileInfo(trackPath).fileName();
              QString uiMsg;
              if (ev.errorCode == log::ErrorCode::TrackWmaCodecRejected) {
                uiMsg = tr("Folder session stopped in Deck %1: '%2' uses WMA "
                           "audio format, which is not supported due to "
                           "licensing policy (Error %3).")
                            .arg(deckStr, trackName)
                            .arg(ev.errorCode);
              } else if (ev.errorCode ==
                         log::ErrorCode::TrackDsdCodecRejected) {
                uiMsg = tr("Folder session stopped in Deck %1: '%2' uses DSD "
                           "audio format, which is not supported (Error %3).")
                            .arg(deckStr, trackName)
                            .arg(ev.errorCode);
              } else {
                uiMsg = tr("Folder session stopped in Deck %1: '%2' uses AAC "
                           "audio format, which is not supported due to "
                           "licensing policy (Error %3).")
                            .arg(deckStr, trackName)
                            .arg(ev.errorCode);
              }
              recordTrackLoadFailure(
                  deckStr, trackPath.isEmpty() ? folderPath : trackPath,
                  ev.errorCode, uiMsg);
            }
            emit folderSessionEnded(deckStr, reasonStr, folderPath,
                                    static_cast<int>(ev.trackIndex),
                                    static_cast<int>(ev.totalTracks));
            emit deckStateChanged(deckStr);
          });
    }
  }

  auto canonPath = [](const std::string &p) -> QString {
    if (p.empty())
      return QString();
    std::error_code ec;
    const auto cp = std::filesystem::weakly_canonical(p, ec);
    return ec ? QString::fromStdString(p) : QString::fromStdString(cp.string());
  };

  // Wire targeted workspace playback-stop guard (only stops decks matching
  // affectedPaths)
  engine::workspace::WorkspaceManager::instance().setStopPlaybackCallback(
      [this, canonPath](const QStringList &affectedPaths) {
        if (!m_deckManager)
          return;
        QStringList canonAffected;
        canonAffected.reserve(affectedPaths.size());
        for (const QString &ap : affectedPaths) {
          canonAffected.append(canonPath(ap.toStdString()));
        }
        for (char cid : {'A', 'B', 'C', 'D'}) {
          if (auto *d = m_deckManager->deck(cid)) {
            const QString loadedCanon = canonPath(d->trackInfo().path);
            if (canonAffected.isEmpty() ||
                (!loadedCanon.isEmpty() &&
                 canonAffected.contains(loadedCanon))) {
              d->stop("workspace_file_changed");
              emit deckStateChanged(QString(cid));
            }
          }
        }
      });

  // Wire workspace Stage-2 external modification metadata reload callback
  engine::workspace::WorkspaceManager::instance().setMetadataReloadCallback(
      [this, canonPath](const QStringList &modifiedAbsPaths) {
        if (!m_deckManager || modifiedAbsPaths.isEmpty())
          return;
        QStringList canonMod;
        canonMod.reserve(modifiedAbsPaths.size());
        for (const QString &mp : modifiedAbsPaths) {
          canonMod.append(canonPath(mp.toStdString()));
        }
        for (char cid : {'A', 'B', 'C', 'D'}) {
          if (auto *d = m_deckManager->deck(cid)) {
            const QString loadedCanon = canonPath(d->trackInfo().path);
            if (!loadedCanon.isEmpty() && canonMod.contains(loadedCanon)) {
              d->reloadMetadata();
              emit deckStateChanged(QString(cid));
            }
          }
        }
      });
  m_renderEngine.setWorkspacePath(
      engine::workspace::WorkspaceManager::instance().openWorkspacePath());

  // 2. Initialize Control Thread DSP Parameter Snapshots (P0-21)
  m_uiPeq.configure(48000.0);
  m_uiPeq.setPreampDb(0.0);
  m_uiPeq.setEnabled(false);

  m_uiGeq.configure(48000.0);
  m_uiGeq.setEnabled(false);

  m_uiFilter.configure(48000.0);
  m_uiFilter.setHpfTrimDb(0.0, 0.0, 0);
  m_uiFilter.setLpfTrimDb(0.0, 0.0, 0);
  m_uiFilter.setHpfEnabled(false);
  m_uiFilter.setLpfEnabled(false);

  m_uiComp.configure(48000.0);
  m_uiComp.setEnabled(false);

  m_uiLimiter.configure(48000.0);
  m_uiLimiter.setEnabled(false);

  m_uiReverb.configure(48000.0);
  m_uiReverb.setEnabled(false);

  m_uiListeningCorrection.configure(48000.0);
  m_uiListeningCorrection.setEnabled(true);
  m_uiListeningCorrection.applyPreset("Monitor Flat");

  // Phase 3: External Insert Node (Default to OFF / Bypassed); transport is
  // bound in setupAudioBackend()
  m_calActive = false;
  m_calSettleTicks = 0;
  m_calCompletedProbes = 0;
  if (m_calProbeTimer) {
    m_calProbeTimer->stop();
  }
  m_insertNode = std::make_shared<engine::insert::ExternalInsertNode>(
      "External Insert", engine::pipeline::NodeAffiliation::RenderCommon);
  m_insertNode->bridge().setRequireLiveTransport(true);
  m_insertNode->setBypassed(true);

  // 3. Construct Master and Listening Chains with isolated DSP nodes (P0-08,
  // P0-21) Section 5.1: Mastering DSP belongs in Master Chain (upstream of
  // Render Tap) Initial state: optional master DSPs start bypassed matching
  // spec §5.3-5.6 and EngineController model.
  auto masterChain = std::make_unique<engine::pipeline::AudioChain>(
      "Master Chain", engine::pipeline::ChainPurpose::MasteringChain);
  auto peqNode = std::make_shared<engine::pipeline::ParametricEqNode>(
      "Master PEQ", engine::pipeline::NodeAffiliation::RenderCommon);
  peqNode->setBypassed(true);
  masterChain->appendNode(std::move(peqNode));

  auto geqNode =
      std::make_shared<engine::pipeline::GraphicEqNode>("Graphic EQ");
  geqNode->setBypassed(true);
  masterChain->appendNode(std::move(geqNode));

  auto filterNode =
      std::make_shared<engine::pipeline::HighLowPassNode>("HPF / LPF");
  filterNode->setBypassed(true);
  masterChain->appendNode(std::move(filterNode));

  auto compNode =
      std::make_shared<engine::pipeline::CompressorNode>("Compressor");
  compNode->setBypassed(true);
  masterChain->appendNode(std::move(compNode));

  masterChain->appendNode(m_insertNode->clone());

  auto reverbNode = std::make_shared<engine::pipeline::ReverbNode>("Reverb");
  reverbNode->setBypassed(true);
  masterChain->appendNode(std::move(reverbNode));

  auto limiterNode =
      std::make_shared<engine::pipeline::PeakLimiterNode>("Peak Limiter");
  limiterNode->setBypassed(true);
  masterChain->appendNode(std::move(limiterNode));
  masterChain->configure(48000.0);

  // Listening Correction Chain strictly contains Listening Correction ONLY
  auto listeningChain = std::make_unique<engine::pipeline::AudioChain>(
      "Listening Chain",
      engine::pipeline::ChainPurpose::ListeningCorrectionChain);
  auto listenNode = std::make_shared<engine::pipeline::ParametricEqNode>(
      "Listening Correction",
      engine::pipeline::NodeAffiliation::ListeningCorrection);
  listenNode->setBypassed(false);
  listenNode->configure(48000.0);
  listeningChain->appendNode(std::move(listenNode));

  // 4. Initialize Audio Pipeline with Logical Render Tap
  m_pipeline = std::make_shared<engine::pipeline::AudioPipeline>(48000.0);
  m_pipeline->setTransportStopped(true);
  m_pipeline->swapMasterChain(std::move(masterChain));
  m_pipeline->swapListeningChain(std::move(listeningChain));
  m_pipeline->paramMailbox().setListeningPreset("Monitor Flat");

  m_gainSmootherL.configure(48000.0, 15.0);
  m_gainSmootherR.configure(48000.0, 15.0);
  m_gainSmootherL.reset(m_masterGainL.load(std::memory_order_relaxed));
  m_gainSmootherR.reset(m_masterGainR.load(std::memory_order_relaxed));

  // Synchronize initial Master DSP state (all bypassed) into offline
  // RenderEngine template
  syncMasterDspToRenderEngine();

  // 5. Initialize Active Audio Backend (PipeWire default or saved JACK)
  const bool hasSettings = SettingsManager::instance().isLoaded();
  QString initBackend = QStringLiteral("PipeWire");
  if (hasSettings &&
      SettingsManager::instance().audioBackend().trimmed().compare(
          QStringLiteral("JACK"), Qt::CaseInsensitive) == 0) {
    initBackend = QStringLiteral("JACK");
  }
  const bool backendOk = setupAudioBackend(
      initBackend,
      /*fallbackToOfflineOnStartFailure=*/
      (initBackend == QStringLiteral("PipeWire") || offlineMode),
      /*preserveTargetDevice=*/true);
  if (!backendOk && initBackend == QStringLiteral("PipeWire")) {
    return false;
  }

  // Periodic check for seamless track auto-advancement in Folder Sessions
  // (P0-10)
  if (!m_trackTimer) {
    m_trackTimer = new QTimer(this);
    connect(m_trackTimer, &QTimer::timeout, this, [this]() {
      if (!m_deckManager)
        return;
      for (char c : {'A', 'B', 'C', 'D'}) {
        auto *d = m_deckManager->deck(c);
        if (!d)
          continue;

        const auto eofResults = d->processPendingEof();
        for (const auto &res : eofResults) {
          auto rejectErrorCode =
              [](engine::deck::AutoAdvanceRejectReason r) -> int32_t {
            using R = engine::deck::AutoAdvanceRejectReason;
            switch (r) {
            case R::DuplicateEof:
              return log::ErrorCode::AutoAdvanceDuplicateEof;
            case R::StalePlaybackGeneration:
              return log::ErrorCode::AutoAdvanceStaleGeneration;
            case R::StaleDecoderRequest:
              return log::ErrorCode::AutoAdvanceStaleRequest;
            case R::TransitionInProgress:
              return log::ErrorCode::AutoAdvanceTransitionInProgress;
            case R::SessionInactive:
            case R::DeckLocked:
              return log::ErrorCode::AutoAdvanceSessionInactive;
            case R::TransportNotPlaying:
              return log::ErrorCode::AutoAdvanceNotPlaying;
            case R::TrackIdentityMismatch:
              return log::ErrorCode::AutoAdvanceTrackMismatch;
            case R::OpenTrackFailed:
              return log::ErrorCode::TrackOpenFailed;
            default:
              return 0;
            }
          };

          const QString eventSourceStr =
              QString::fromLatin1(engine::deck::toSourceString(res.source));
          const QString rejectReasonStr = QString::fromLatin1(
              engine::deck::toReasonString(res.rejectReason));

          // Log EOF notification diagnostics (both valid and rejected)
          {
            QJsonObject eofDet;
            eofDet.insert(QStringLiteral("deck"), QString(c));
            eofDet.insert(QStringLiteral("session_id"),
                          log::LogService::instance().sessionId());
            eofDet.insert(QStringLiteral("folder_session_id"),
                          static_cast<qint64>(res.folderSessionId));
            eofDet.insert(QStringLiteral("playback_generation"),
                          static_cast<qint64>(res.playbackGenerationBefore));
            eofDet.insert(QStringLiteral("decoder_request_id"),
                          static_cast<qint64>(res.decoderRequestIdBefore));
            eofDet.insert(QStringLiteral("track_identity"),
                          QString::fromStdString(res.pathFrom));
            eofDet.insert(QStringLiteral("event_source"), eventSourceStr);
            eofDet.insert(QStringLiteral("event_timestamp"),
                          static_cast<qint64>(res.eventTimestampMs));
            eofDet.insert(QStringLiteral("received_timestamp"),
                          static_cast<qint64>(res.receivedTimestampMs));
            eofDet.insert(QStringLiteral("valid"), res.validNotification);
            if (d->eofQueueOverflowCount() > 0) {
              eofDet.insert(QStringLiteral("eof_queue_overflow_count"),
                            static_cast<qint64>(d->eofQueueOverflowCount()));
            }
            if (d->eofQueueFullCount() > 0) {
              eofDet.insert(QStringLiteral("eof_queue_full_count"),
                            static_cast<qint64>(d->eofQueueFullCount()));
            }
            if (d->eofQueueCasContentionCount() > 0) {
              eofDet.insert(
                  QStringLiteral("eof_queue_cas_contention_count"),
                  static_cast<qint64>(d->eofQueueCasContentionCount()));
            }
            if (d->eofOverflowCasContentionCount() > 0) {
              eofDet.insert(
                  QStringLiteral("eof_overflow_cas_contention_count"),
                  static_cast<qint64>(d->eofOverflowCasContentionCount()));
            }
            if (d->eofOverflowDropCount() > 0) {
              eofDet.insert(QStringLiteral("eof_overflow_drop_count"),
                            static_cast<qint64>(d->eofOverflowDropCount()));
            }
            if (!res.validNotification) {
              eofDet.insert(QStringLiteral("invalid_reason"), rejectReasonStr);
            }
            log::LogService::instance().log(
                QStringLiteral("FolderSession"),
                QStringLiteral("EofNotification"),
                res.validNotification ? QStringLiteral("Success")
                                      : QStringLiteral("Ignored"),
                res.validNotification
                    ? QString(
                          "Valid EOF notification on Deck %1 (gen=%2, req=%3)")
                          .arg(c)
                          .arg(res.playbackGenerationBefore)
                          .arg(res.decoderRequestIdBefore)
                    : QString("Ignored EOF notification on Deck %1 (%2)")
                          .arg(c, rejectReasonStr),
                QStringLiteral("Deck"), QString(c),
                QString::fromUtf8(
                    QJsonDocument(eofDet).toJson(QJsonDocument::Compact)),
                QString(), QString(),
                res.validNotification ? 0 : rejectErrorCode(res.rejectReason),
                0.0);
          }

          if (!res.executed) {
            continue;
          }

          if (res.advanced) {
            ++m_advanceSeq;
            if (m_deckManager && m_deckManager->activeDeckId() == c &&
                m_deckManager->activeHoldSeq() == 0) {
              m_deckManager->armTransportFadeIn();
            }
            QJsonObject det;
            det.insert(QStringLiteral("session_id"),
                       log::LogService::instance().sessionId());
            det.insert(QStringLiteral("folder_session_id"),
                       static_cast<qint64>(res.folderSessionId));
            det.insert(QStringLiteral("deck"), QString(c));
            det.insert(QStringLiteral("advance_seq"),
                       static_cast<qint64>(m_advanceSeq));
            det.insert(QStringLiteral("playback_generation"),
                       static_cast<qint64>(res.playbackGenerationAfter));
            det.insert(QStringLiteral("playback_generation_before"),
                       static_cast<qint64>(res.playbackGenerationBefore));
            det.insert(QStringLiteral("decoder_request_id"),
                       static_cast<qint64>(res.decoderRequestIdAfter));
            det.insert(QStringLiteral("decoder_request_id_before"),
                       static_cast<qint64>(res.decoderRequestIdBefore));
            det.insert(QStringLiteral("track_index_from"), res.trackIndexFrom);
            det.insert(QStringLiteral("track_index_to"), res.trackIndexTo);
            det.insert(QStringLiteral("path_from"),
                       QString::fromStdString(res.pathFrom));
            det.insert(QStringLiteral("path_to"),
                       QString::fromStdString(res.pathTo));
            det.insert(QStringLiteral("trigger"), QStringLiteral("auto_eof"));
            det.insert(QStringLiteral("event_source"), eventSourceStr);
            det.insert(QStringLiteral("event_timestamp"),
                       static_cast<qint64>(res.eventTimestampMs));
            det.insert(QStringLiteral("transition_start_timestamp"),
                       static_cast<qint64>(res.transitionStartTimestampMs));
            det.insert(QStringLiteral("transition_complete_timestamp"),
                       static_cast<qint64>(res.transitionCompleteTimestampMs));
            det.insert(QStringLiteral("result"), QStringLiteral("success"));
            det.insert(QStringLiteral("failure_reason"), QString());

            const auto openSnap = d->worker().readOpenTransitionSnapshot();
            if (openSnap.valid) {
              QJsonObject ot;
              ot.insert(QStringLiteral("open_seq"),
                        static_cast<qint64>(openSnap.openSeq));
              ot.insert(QStringLiteral("request_id"),
                        static_cast<qint64>(openSnap.requestId));
              ot.insert(QStringLiteral("open_wait_ms"),
                        openSnap.openRequestedNs > 0 &&
                                openSnap.openProcessStartNs >=
                                    openSnap.openRequestedNs
                            ? static_cast<double>(openSnap.openProcessStartNs -
                                                  openSnap.openRequestedNs) /
                                  1e6
                            : 0.0);
              ot.insert(QStringLiteral("worker_wake_delay_ms"),
                        openSnap.cmdNotifiedNs > 0 &&
                                openSnap.workerWokeNs >= openSnap.cmdNotifiedNs
                            ? static_cast<double>(openSnap.workerWokeNs -
                                                  openSnap.cmdNotifiedNs) /
                                  1e6
                            : 0.0);
              ot.insert(QStringLiteral("decoder_open_ms"),
                        static_cast<double>(std::max<int64_t>(
                            0, openSnap.decoderOpenEndNs -
                                   openSnap.decoderOpenStartNs)) /
                            1e6);
              ot.insert(
                  QStringLiteral("eof_to_play_cleared_ms"),
                  static_cast<double>(std::max<int64_t>(
                      0, openSnap.playingClearedNs - openSnap.eofClearedNs)) /
                      1e6);
              ot.insert(QStringLiteral("resampler_config_ms"),
                        static_cast<double>(std::max<int64_t>(
                            0, openSnap.resamplerConfigEndNs -
                                   openSnap.resamplerConfigStartNs)) /
                            1e6);
              ot.insert(
                  QStringLiteral("prefill_ms"),
                  static_cast<double>(std::max<int64_t>(
                      0, openSnap.prefillEndNs - openSnap.prefillStartNs)) /
                      1e6);
              ot.insert(QStringLiteral("first_pcm_ms"),
                        openSnap.openRequestedNs > 0 &&
                                openSnap.firstPcmSupplyNs >=
                                    openSnap.openRequestedNs
                            ? static_cast<double>(openSnap.firstPcmSupplyNs -
                                                  openSnap.openRequestedNs) /
                                  1e6
                            : 0.0);
              ot.insert(QStringLiteral("total_open_ms"),
                        openSnap.openRequestedNs > 0 &&
                                openSnap.openCompleteNs >=
                                    openSnap.openRequestedNs
                            ? static_cast<double>(openSnap.openCompleteNs -
                                                  openSnap.openRequestedNs) /
                                  1e6
                            : 0.0);
              ot.insert(QStringLiteral("prefill_input_frames"),
                        static_cast<qint64>(openSnap.prefillInputFrames));
              ot.insert(QStringLiteral("prefill_ring_frames"),
                        static_cast<qint64>(openSnap.prefillRingAvailAfter));
              ot.insert(QStringLiteral("eof_before"), openSnap.eofBefore);
              ot.insert(QStringLiteral("playing_before"),
                        openSnap.playingBefore);
              det.insert(QStringLiteral("open_transition"), ot);
            }

            log::LogService::instance().log(
                QStringLiteral("FolderSession"), QStringLiteral("AutoAdvance"),
                QStringLiteral("Success"),
                QString("Auto-advanced Deck %1 [%2 -> %3] (seq=%4)")
                    .arg(c)
                    .arg(res.trackIndexFrom)
                    .arg(res.trackIndexTo)
                    .arg(m_advanceSeq),
                QStringLiteral("Deck"), QString(c),
                QString::fromUtf8(
                    QJsonDocument(det).toJson(QJsonDocument::Compact)));
          } else {
            const bool completed =
                (res.rejectReason ==
                 engine::deck::AutoAdvanceRejectReason::EndOfFolder);
            QJsonObject det;
            det.insert(QStringLiteral("session_id"),
                       log::LogService::instance().sessionId());
            det.insert(QStringLiteral("folder_session_id"),
                       static_cast<qint64>(res.folderSessionId));
            det.insert(QStringLiteral("deck"), QString(c));
            det.insert(QStringLiteral("advance_seq"),
                       static_cast<qint64>(m_advanceSeq));
            det.insert(QStringLiteral("playback_generation"),
                       static_cast<qint64>(res.playbackGenerationAfter));
            det.insert(QStringLiteral("decoder_request_id"),
                       static_cast<qint64>(res.decoderRequestIdAfter));
            det.insert(QStringLiteral("track_index_from"), res.trackIndexFrom);
            det.insert(QStringLiteral("track_index_to"), res.trackIndexTo);
            det.insert(QStringLiteral("path_from"),
                       QString::fromStdString(res.pathFrom));
            det.insert(QStringLiteral("path_to"),
                       QString::fromStdString(res.pathTo));
            det.insert(QStringLiteral("trigger"), QStringLiteral("auto_eof"));
            det.insert(QStringLiteral("event_source"), eventSourceStr);
            det.insert(QStringLiteral("event_timestamp"),
                       static_cast<qint64>(res.eventTimestampMs));
            det.insert(QStringLiteral("transition_start_timestamp"),
                       static_cast<qint64>(res.transitionStartTimestampMs));
            det.insert(QStringLiteral("transition_complete_timestamp"),
                       static_cast<qint64>(res.transitionCompleteTimestampMs));
            det.insert(QStringLiteral("result"),
                       completed ? QStringLiteral("completed")
                                 : QStringLiteral("failed"));
            det.insert(QStringLiteral("failure_reason"), rejectReasonStr);
            det.insert(QStringLiteral("reason"), rejectReasonStr);
            det.insert(QStringLiteral("tracks_played"), res.trackIndexFrom + 1);
            const int32_t autoAdvErrCode =
                completed ? 0
                          : engine::decoder::rejectedCodecErrorCodeFromError(
                                d->lastFolderSessionError(),
                                rejectErrorCode(res.rejectReason));
            log::LogService::instance().log(
                QStringLiteral("FolderSession"), QStringLiteral("AutoAdvance"),
                completed ? QStringLiteral("Info") : QStringLiteral("Failed"),
                completed
                    ? QString("Folder session completed in Deck %1").arg(c)
                    : QString(
                          "Folder session AutoAdvance failed in Deck %1 (%2)")
                          .arg(c, rejectReasonStr),
                QStringLiteral("Deck"), QString(c),
                QString::fromUtf8(
                    QJsonDocument(det).toJson(QJsonDocument::Compact)),
                QString(), QString(), autoAdvErrCode, 0.0);
            if (m_pipeline && m_deckManager->activeDeckId() == c) {
              m_pipeline->setTransportStopped(true);
              m_pipeline->resetTruePeakHold();
              emit dspTelemetryChanged();
            }
          }
          const bool trackChanged = d->checkAndResetTrackChanged();
          if (m_waveformExtractor && !d->trackInfo().path.empty()) {
            m_waveformExtractor->requestWaveform(d->trackInfo().path);
          }
          if (const auto *ra = d->folderSession().readAheadTrack()) {
            if (m_waveformExtractor && !ra->path.empty()) {
              m_waveformExtractor->requestWaveform(ra->path);
            }
          }
          (void)trackChanged;
          emit deckStateChanged(QString(c));
        }

        if (d->checkAndResetTrackChanged()) {
          if (m_waveformExtractor && !d->trackInfo().path.empty()) {
            m_waveformExtractor->requestWaveform(d->trackInfo().path);
          }
          if (const auto *ra = d->folderSession().readAheadTrack()) {
            if (m_waveformExtractor && !ra->path.empty()) {
              m_waveformExtractor->requestWaveform(ra->path);
            }
          }
          emit deckStateChanged(QString(c));
        }
      }
    });
  }
  m_trackTimer->start(50);

  // Periodic check for dynamic DSP telemetry (Compressor / Limiter GR, VU
  // levels) & audio health
  if (!m_dspTimer) {
    m_dspTimer = new QTimer(this);
    connect(m_dspTimer, &QTimer::timeout, this, [this]() {
      emit dspTelemetryChanged();
      emit diagnosticsChanged();
      checkBitPerfectVerificationTransition();
      pollExternalInsertHealth();
      if (++m_healthCheckTick >= 30) { // ~1 second interval
        m_healthCheckTick = 0;
        checkAudioHealthAndGraph();
      }
    });
  }
  m_dspTimer->start(33); // ~30 fps telemetry updates

  // 6. Initialize Logging Service & baseline session metrics
  log::LogService::instance().start();
  m_sessionStartTime = std::chrono::steady_clock::now();
  m_lastXrunLogTime = m_sessionStartTime;
  m_advanceSeq = 0;
  m_pendingXrunDelta = 0;
  if (m_audioOutput) {
    const auto diag = m_audioOutput->diagnostics();
    m_lastReportedXruns = diag.xrunCount;
    m_lastGraphSampleRate = diag.sampleRate;
    m_lastGraphBufferFrames = (diag.negotiatedQuantum > 0)
                                  ? diag.negotiatedQuantum
                                  : diag.bufferFrames;
    m_lastDirectModeStatus = static_cast<int>(diag.directModeStatus);
  }
  m_lastDroppedLogCount = log::LogService::instance().droppedLogCount();
  m_lastDeckUnderruns = {0, 0, 0, 0};

  log::LogService::instance().log(
      "AudioEngine", "Initialize", "Success",
      QString(
          "Desk32 Studio Console engine initialized successfully (backend=%1).")
          .arg(m_activeAudioBackend),
      "System", m_activeAudioBackend);

  if (!m_settingsSaveDebounceTimer) {
    m_settingsSaveDebounceTimer = new QTimer(this);
    m_settingsSaveDebounceTimer->setSingleShot(true);
    m_settingsSaveDebounceTimer->setInterval(250);
    connect(m_settingsSaveDebounceTimer, &QTimer::timeout, this, []() {
      if (SettingsManager::instance().isLoaded()) {
        SettingsManager::instance().save();
      }
    });
  }

  applyInitialSettingsIfLoaded();

  return true;
}

bool EngineController::setupAudioBackend(const QString &backendName,
                                         bool fallbackToOfflineOnStartFailure,
                                         bool preserveTargetDevice) {
  const bool isJack = backendName.trimmed().compare(QStringLiteral("JACK"),
                                                    Qt::CaseInsensitive) == 0;
  const QString normalizedBackend =
      isJack ? QStringLiteral("JACK") : QStringLiteral("PipeWire");

  if (m_calActive) {
    finishHardwareCalibration(false, true);
  }
  if (m_insertNode) {
    const auto st = m_insertNode->bridge().state();
    if (st != engine::insert::InsertState::NotConfigured &&
        st != engine::insert::InsertState::Disconnected) {
      m_insertNode->bridge().handleDisconnect();
      syncExternalInsertBypassToPipeline(true);
      emit externalInsertStatusChanged();
    }
  }

  if (m_audioOutput) {
    m_audioOutput->shutdown();
    m_audioOutput.reset();
  }
  m_audioControlManager.reset();
  m_activeAudioBackend = normalizedBackend;

  if (m_insertNode) {
    if (isJack) {
      m_insertTransport =
          std::make_shared<engine::insert::JackInsertTransport>();
    } else {
      m_insertTransport =
          std::make_shared<engine::insert::PipeWireInsertTransport>();
    }
    m_insertTransport->setSimulationMode(m_offlineMode);
    m_insertNode->bridge().setTransport(m_insertTransport);
  }

  const bool hasSettings = SettingsManager::instance().isLoaded();
  const double curFixed =
      m_fixedGraphSampleRate.load(std::memory_order_relaxed);
  const uint32_t initSampleRate =
      hasSettings ? static_cast<uint32_t>(std::llround(std::clamp(
                        SettingsManager::instance().audioFixedSampleRate(),
                        8000.0, 768000.0)))
                  : static_cast<uint32_t>(
                        std::llround(std::clamp(curFixed, 8000.0, 768000.0)));
  const uint32_t initBufferFrames =
      hasSettings
          ? static_cast<uint32_t>(std::clamp(
                SettingsManager::instance().audioBufferFrames(), 16, 16384))
          : 256u;

  if (isJack) {
    auto jackOut = std::make_unique<engine::backend::JackAudioOutput>();
    if (hasSettings) {
      const QString clientName =
          SettingsManager::instance()
              .value(QStringLiteral("audio.jack.client_name"),
                     QStringLiteral("Desk32"))
              .toString();
      const bool autoConnect =
          SettingsManager::instance()
              .value(QStringLiteral("audio.jack.auto_connect"), true)
              .toBool();
      jackOut->setClientName(clientName.toStdString());
      jackOut->setAutoConnect(autoConnect);
    }
    if (m_offlineMode) {
      jackOut->setOfflineSimulationMode(true);
    }
    auto *jackPtr = jackOut.get();
    m_audioOutput = std::move(jackOut);
    m_audioControlManager =
        std::make_unique<engine::backend::AudioControlManager>(
            std::make_unique<engine::backend::JackControlAdapter>(jackPtr));
  } else {
    auto pwOut = std::make_unique<engine::backend::PipeWireAudioOutput>();
    if (m_offlineMode) {
      pwOut->setOfflineSimulationMode(true);
    }
    auto *pwPtr = pwOut.get();
    m_audioOutput = std::move(pwOut);
    m_audioControlManager =
        std::make_unique<engine::backend::AudioControlManager>(
            std::make_unique<engine::backend::PipeWireControlAdapter>(pwPtr));
  }

  if (!m_audioOutput->initialize(initSampleRate, initBufferFrames)) {
    log::LogService::instance().start();
    QJsonObject det;
    det.insert(QStringLiteral("stage"),
               isJack ? QStringLiteral("jack_client_init")
                      : QStringLiteral("pipewire_context_init"));
    log::LogService::instance().log(
        "AudioEngine", "Initialize", "Failed",
        QString("Failed to initialize %1 audio output.").arg(normalizedBackend),
        "System", normalizedBackend,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
        QString(), QString(),
        isJack ? log::ErrorCode::JackInitFailed
               : log::ErrorCode::PipeWireInitFailed,
        0.0);
    emit diagnosticsChanged();
    return false;
  }

  if (hasSettings && preserveTargetDevice) {
    const QString savedDevice = SettingsManager::instance().audioTargetDevice();
    if (!savedDevice.isEmpty()) {
      std::string devErr;
      if (!m_audioControlManager->selectOutputDevice(savedDevice.toStdString(),
                                                     &devErr)) {
        m_audioControlManager->selectOutputDevice("default");
      }
    }
  }
  if (hasSettings && !isJack) {
    const QString savedFmt =
        SettingsManager::instance().audioPcmFormat().trimmed().toUpper();
    using engine::backend::OutputPcmFormat;
    OutputPcmFormat fmt = OutputPcmFormat::F32LE;
    if (savedFmt == QStringLiteral("S24_32LE") ||
        savedFmt == QStringLiteral("S24_32")) {
      fmt = OutputPcmFormat::S24_32LE;
    } else if (savedFmt == QStringLiteral("S16LE") ||
               savedFmt == QStringLiteral("S16")) {
      fmt = OutputPcmFormat::S16LE;
    } else if (savedFmt == QStringLiteral("S32LE") ||
               savedFmt == QStringLiteral("S32")) {
      fmt = OutputPcmFormat::S32LE;
    }
    m_audioControlManager->setPreferredPcmFormat(fmt);
  }

  m_audioOutput->setRawPcmAudioCallback(
      [this](void *outInterleaved, size_t frames,
             engine::backend::OutputPcmFormat fmt) {
        using engine::backend::OutputPcmFormat;
        const size_t frameBytes =
            static_cast<size_t>(
                engine::backend::outputPcmFormatBytesPerSample(fmt)) *
            2u;
        if (!m_deckManager || !m_pipeline) {
          std::memset(outInterleaved, 0, frames * frameBytes);
          return;
        }

        engine::format::SampleFormat sampleFmt =
            engine::format::SampleFormat::Float32;
        switch (fmt) {
        case OutputPcmFormat::F32LE:
          sampleFmt = engine::format::SampleFormat::Float32;
          break;
        case OutputPcmFormat::S24_32LE:
          sampleFmt = engine::format::SampleFormat::Int24_32;
          break;
        case OutputPcmFormat::S32LE:
          sampleFmt = engine::format::SampleFormat::Int32;
          break;
        case OutputPcmFormat::S16LE:
          sampleFmt = engine::format::SampleFormat::Int16;
          break;
        }

        const int curRoute =
            m_outputRoutingMode.load(std::memory_order_relaxed);
        m_pipeline->setOutputMode(
            curRoute == 1 ? engine::routing::OutputPathMode::RenderMonitorPath
                          : engine::routing::OutputPathMode::ListeningPath);

        size_t remaining = frames;
        size_t offset = 0;
        while (remaining > 0) {
          const size_t chunk = std::min(remaining, size_t(4096));
          m_deckManager->renderActiveBlock(m_audioInL.data(), m_audioInR.data(),
                                           chunk);

          const bool isMuted = m_masterMute.load(std::memory_order_relaxed);
          const bool isMutedL = m_masterMuteL.load(std::memory_order_relaxed);
          const bool isMutedR = m_masterMuteR.load(std::memory_order_relaxed);
          const double bal = m_masterBalance.load(std::memory_order_relaxed);
          const double balGainL = (bal > 0.0) ? std::max(0.0, 1.0 - bal) : 1.0;
          const double balGainR = (bal < 0.0) ? std::max(0.0, 1.0 + bal) : 1.0;
          m_gainSmootherL.setTarget(
              (isMuted || isMutedL)
                  ? 0.0
                  : (m_masterGainL.load(std::memory_order_relaxed) * balGainL));
          m_gainSmootherR.setTarget(
              (isMuted || isMutedR)
                  ? 0.0
                  : (m_masterGainR.load(std::memory_order_relaxed) * balGainR));
          const auto *activeD = m_deckManager->activeDeck();
          const auto activeState = activeD
                                       ? activeD->state()
                                       : engine::deck::TransportState::Stopped;
          const bool activeStopped =
              (activeState == engine::deck::TransportState::Stopped);
          const bool activePaused =
              (activeState == engine::deck::TransportState::Paused);
          if (m_pipeline->isTransportPaused() != activePaused) {
            m_pipeline->setTransportPaused(activePaused);
          }
          if (activeStopped) {
            if (!m_pipeline->isTransportStopped()) {
              m_pipeline->setTransportStopped(true);
              m_pipeline->resetTruePeakHold();
            }
          } else {
            if (m_pipeline->isTransportStopped()) {
              m_pipeline->setTransportStopped(false);
            }
          }
          const double levelMatchGain =
              activeD ? activeD->levelMatchLinearGain() : 1.0;
          const bool directBypass =
              m_directModeEnabled.load(std::memory_order_acquire);
          const bool formatUsesDither = (fmt == OutputPcmFormat::S24_32LE ||
                                         fmt == OutputPcmFormat::S16LE);
          if (m_audioOutput) {
            m_audioOutput->setDitherActiveState(
                formatUsesDither && m_pipeline->liveDitherEnabled() &&
                !directBypass);
          }

          uint8_t *chunkOut =
              static_cast<uint8_t *>(outInterleaved) + (offset * frameBytes);
          m_pipeline->process(m_audioInL.data(), m_audioInR.data(), chunk,
                              chunkOut, sampleFmt, true, &m_gainSmootherL,
                              &m_gainSmootherR, levelMatchGain, directBypass);

          remaining -= chunk;
          offset += chunk;
        }
      });

  bool startOk = m_audioOutput->start();
  if (!startOk && fallbackToOfflineOnStartFailure) {
    m_audioOutput->setOfflineSimulationMode(true);
    if (m_insertTransport) {
      m_insertTransport->setSimulationMode(true);
    }
    startOk = m_audioOutput->start();
  }
  if (!startOk) {
    log::LogService::instance().start();
    QJsonObject det;
    det.insert(QStringLiteral("stage"),
               isJack ? QStringLiteral("jack_stream_start")
                      : QStringLiteral("pipewire_stream_start"));
    log::LogService::instance().log(
        "AudioEngine", "StartStream", "Failed",
        QString("Failed to start %1 audio output stream.")
            .arg(normalizedBackend),
        "System", normalizedBackend,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
        QString(), QString(),
        isJack ? log::ErrorCode::JackStartFailed
               : log::ErrorCode::PipeWireStartFailed,
        0.0);
    emit diagnosticsChanged();
    return false;
  }

  updateSourceBitDepthFromActiveDeck();
  const auto diag = m_audioOutput->diagnostics();
  if (diag.sampleRate > 0 && m_deckManager && m_pipeline &&
      (std::abs(m_deckManager->graphRate() -
                static_cast<double>(diag.sampleRate)) > 0.5 ||
       std::abs(m_pipeline->graphSampleRate() -
                static_cast<double>(diag.sampleRate)) > 0.5)) {
    const double actualSr = static_cast<double>(diag.sampleRate);
    m_deckManager->setGraphRate(actualSr);
    m_pipeline->setGraphSampleRate(actualSr);
    syncUiDspSampleRate(actualSr);
    m_gainSmootherL.configure(actualSr, 15.0);
    m_gainSmootherR.configure(actualSr, 15.0);
    emit graphSampleRateChanged(actualSr);
  }
  m_lastReportedXruns = diag.xrunCount;
  m_lastGraphSampleRate = diag.sampleRate;
  m_lastGraphBufferFrames =
      (diag.negotiatedQuantum > 0) ? diag.negotiatedQuantum : diag.bufferFrames;
  m_lastDirectModeStatus = static_cast<int>(diag.directModeStatus);

  emit audioBackendChanged(m_activeAudioBackend);
  emit diagnosticsChanged();
  return true;
}

QStringList EngineController::availableAudioBackends() const {
  return {QStringLiteral("PipeWire"), QStringLiteral("JACK")};
}

QString EngineController::audioBackend() const { return m_activeAudioBackend; }

bool EngineController::setAudioBackend(const QString &backendName) {
  const QString trimmed = backendName.trimmed();
  QString normalized;
  if (trimmed.compare(QStringLiteral("PipeWire"), Qt::CaseInsensitive) == 0) {
    normalized = QStringLiteral("PipeWire");
  } else if (trimmed.compare(QStringLiteral("JACK"), Qt::CaseInsensitive) ==
             0) {
    normalized = QStringLiteral("JACK");
  } else {
    return false;
  }

  if (normalized == m_activeAudioBackend && m_audioOutput &&
      m_audioOutput->isInitialized()) {
    return true;
  }

  if (SettingsManager::instance().isLoaded() && !m_applyingInitialSettings) {
    SettingsManager::instance().setAudioBackend(normalized);
    SettingsManager::instance().setAudioTargetDevice(QString());
  }

  const bool ok = setupAudioBackend(normalized, m_offlineMode,
                                    /*preserveTargetDevice=*/false);
  log::LogService::instance().log(
      QStringLiteral("AudioEngine"), QStringLiteral("SwitchAudioBackend"),
      ok ? QStringLiteral("Success") : QStringLiteral("Failed"),
      ok ? QString("Switched active audio backend to %1").arg(normalized)
         : QString("Failed to switch active audio backend to %1")
               .arg(normalized),
      QStringLiteral("Backend"), normalized, QStringLiteral("{}"), QString(),
      QString(), ok ? 0 : log::ErrorCode::JackStartFailed, 0.0);
  return ok;
}

void EngineController::scheduleDeferredSettingsSave() {
  if (!SettingsManager::instance().isLoaded()) {
    return;
  }
  if (m_settingsSaveDebounceTimer && QCoreApplication::instance()) {
    m_settingsSaveDebounceTimer->start();
  } else {
    SettingsManager::instance().save();
  }
}

void EngineController::applyInitialSettingsIfLoaded() {
  auto &sm = SettingsManager::instance();
  if (!sm.isLoaded()) {
    return;
  }
  m_applyingInitialSettings = true;

  const double savedRate = sm.audioFixedSampleRate();
  if (savedRate >= 8000.0 && savedRate <= 768000.0 &&
      std::abs(savedRate - graphSampleRate()) > 0.5) {
    setFixedGraphSampleRate(savedRate);
  } else {
    m_fixedGraphSampleRate.store(savedRate, std::memory_order_relaxed);
  }
  setLiveDitherEnabled(sm.liveDitherEnabled());
  setDirectModeEnabled(sm.directModeDefault());
  setListeningPreset(sm.listeningPreset());
  setReverbLimits(sm.reverbMaxTailSeconds(), sm.reverbMaxProcessingMs());
  setExternalInsertPosition(sm.externalInsertPosition());
  setExternalInsertDisconnectPolicy(sm.externalInsertDisconnectPolicy());

  // Restore persisted Console Controls (Master Fader L/R, Balance, Deck A-D
  // Trim)
  const double savedGainL = sm.masterGainL();
  const double savedGainR = sm.masterGainR();
  const double savedBal = sm.masterBalance();
  setMasterGainL(savedGainL);
  setMasterGainR(savedGainR);
  setMasterBalance(savedBal);
  const double balGainL =
      (savedBal > 0.0) ? std::max(0.0, 1.0 - savedBal) : 1.0;
  const double balGainR =
      (savedBal < 0.0) ? std::max(0.0, 1.0 + savedBal) : 1.0;
  m_gainSmootherL.reset(savedGainL * balGainL);
  m_gainSmootherR.reset(savedGainR * balGainR);

  for (char cid : {'A', 'B', 'C', 'D'}) {
    setDeckLevelMatchDb(QString(cid), sm.deckTrimDb(cid));
  }

  m_applyingInitialSettings = false;
}

void EngineController::recordSessionStart(const QString &graphicsBackend,
                                          const QString &gpuName) {
  m_graphicsBackend = graphicsBackend;
  m_gpuRendererName = gpuName;
  emit diagnosticsChanged();
  if (m_sessionStartRecorded)
    return;
  m_sessionStartRecorded = true;

  QJsonObject det;
#ifdef DESK32_APP_VERSION
  det.insert(QStringLiteral("app_version"), QStringLiteral(DESK32_APP_VERSION));
#else
  det.insert(QStringLiteral("app_version"), QStringLiteral("0.1.0"));
#endif
#ifdef DESK32_GIT_COMMIT
  det.insert(QStringLiteral("git_commit"), QStringLiteral(DESK32_GIT_COMMIT));
#else
  det.insert(QStringLiteral("git_commit"), QStringLiteral("unknown"));
#endif
#ifdef DESK32_GIT_DIRTY
  det.insert(QStringLiteral("git_dirty"), DESK32_GIT_DIRTY != 0);
#endif
  det.insert(QStringLiteral("qt_version"), QString::fromLatin1(qVersion()));
  det.insert(QStringLiteral("os"), QSysInfo::prettyProductName());
  det.insert(QStringLiteral("platform"), QGuiApplication::platformName());
  det.insert(QStringLiteral("desktop_env"),
             QString::fromUtf8(qgetenv("XDG_CURRENT_DESKTOP")));
  det.insert(QStringLiteral("graphics_backend"), graphicsBackend);
  det.insert(QStringLiteral("gpu_name"), gpuName);

  if (m_audioOutput) {
    const auto diag = m_audioOutput->diagnostics();
    const uint32_t effectiveQuantum = (diag.negotiatedQuantum > 0)
                                          ? diag.negotiatedQuantum
                                          : diag.bufferFrames;
    det.insert(QStringLiteral("audio_backend"), m_activeAudioBackend);
    det.insert(QStringLiteral("pipewire_sample_rate_hz"),
               static_cast<int>(diag.sampleRate));
    det.insert(QStringLiteral("pipewire_quantum"),
               static_cast<int>(effectiveQuantum));
    det.insert(QStringLiteral("pipewire_requested_quantum"),
               static_cast<int>(diag.bufferFrames));
    det.insert(QStringLiteral("pipewire_direct_mode"),
               static_cast<int>(diag.directModeStatus));
    det.insert(QStringLiteral("pipewire_device"),
               QString::fromStdString(diag.deviceName));
  }
  det.insert(QStringLiteral("initial_output_path"),
             m_outputRoutingMode.load(std::memory_order_relaxed) == 1
                 ? QStringLiteral("RenderMonitor")
                 : QStringLiteral("Listening"));
  det.insert(QStringLiteral("sample_rate_policy"),
             m_switchingMode.load(std::memory_order_relaxed) == 1
                 ? QStringLiteral("Comparative")
                 : QStringLiteral("Normal"));

  log::LogService::instance().log(
      QStringLiteral("Session"), QStringLiteral("SessionStart"),
      QStringLiteral("Info"),
      QString("Session started (commit=%1, backend=%2, platform=%3)")
          .arg(det["git_commit"].toString(), graphicsBackend,
               det["platform"].toString()),
      QStringLiteral("System"), QStringLiteral("Desk32"),
      QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)));
}

void EngineController::recordSessionEnd(const QString &reason) {
  if (m_sessionEndRecorded)
    return;
  m_sessionEndRecorded = true;

  if (m_deckManager) {
    for (char cid : {'A', 'B', 'C', 'D'}) {
      if (auto *d = m_deckManager->deck(cid)) {
        d->terminateFolderSession("app_shutdown");
      }
    }
  }

  const auto now = std::chrono::steady_clock::now();
  const double uptimeMs =
      (m_sessionStartTime.time_since_epoch().count() > 0)
          ? std::chrono::duration<double, std::milli>(now - m_sessionStartTime)
                .count()
          : 0.0;
  const uint64_t totalXruns =
      m_audioOutput ? m_audioOutput->diagnostics().xrunCount : 0;

  QJsonObject det;
  det.insert(QStringLiteral("reason"), reason);
  det.insert(QStringLiteral("uptime_ms"), uptimeMs);
  det.insert(QStringLiteral("auto_advance_count"),
             static_cast<qint64>(m_advanceSeq));
  det.insert(QStringLiteral("total_xruns"), static_cast<qint64>(totalXruns));

  log::LogService::instance().log(
      QStringLiteral("Session"), QStringLiteral("SessionEnd"),
      QStringLiteral("Success"),
      QString("Session ended (%1, uptime=%2 ms, auto_advance=%3, xruns=%4)")
          .arg(reason)
          .arg(uptimeMs, 0, 'f', 0)
          .arg(m_advanceSeq)
          .arg(totalXruns),
      QStringLiteral("System"), QStringLiteral("Desk32"),
      QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
      QString(), QString(), 0, uptimeMs);
}

void EngineController::syncUiDspSampleRate(double sampleRate) {
  if (sampleRate < 8000.0 || sampleRate > 768000.0) {
    return;
  }
  m_uiPeq.configure(sampleRate);
  m_uiGeq.configure(sampleRate);
  m_uiFilter.configure(sampleRate, m_uiFilter.hpfFrequency(),
                       m_uiFilter.lpfFrequency(), m_uiFilter.hpfSlope(),
                       m_uiFilter.lpfSlope(), m_uiFilter.hpfQ(),
                       m_uiFilter.lpfQ());
  m_uiListeningCorrection.configure(sampleRate);
}

void EngineController::checkAudioHealthAndGraph() {
  (void)engine::workspace::WorkspaceManager::instance()
      .handleMissingOpenWorkspaceRootIfNeeded();
  if (m_pipeline) {
    m_pipeline->reclaimRetiredMemory();
  }
  if (m_audioOutput) {
    const auto diag = m_audioOutput->diagnostics();
    const uint32_t effectiveQuantum = (diag.negotiatedQuantum > 0)
                                          ? diag.negotiatedQuantum
                                          : diag.bufferFrames;

    // 1. Detect graph parameter changes (§6)
    const int curDirect = static_cast<int>(diag.directModeStatus);
    if (diag.sampleRate != m_lastGraphSampleRate ||
        effectiveQuantum != m_lastGraphBufferFrames ||
        curDirect != m_lastDirectModeStatus) {
      QJsonObject det;
      det.insert(QStringLiteral("sample_rate_hz_before"),
                 static_cast<int>(m_lastGraphSampleRate));
      det.insert(QStringLiteral("sample_rate_hz_after"),
                 static_cast<int>(diag.sampleRate));
      det.insert(QStringLiteral("quantum_before"),
                 static_cast<int>(m_lastGraphBufferFrames));
      det.insert(QStringLiteral("quantum_after"),
                 static_cast<int>(effectiveQuantum));
      det.insert(QStringLiteral("direct_mode_before"), m_lastDirectModeStatus);
      det.insert(QStringLiteral("direct_mode_after"), curDirect);
      det.insert(QStringLiteral("device"),
                 QString::fromStdString(diag.deviceName));

      log::LogService::instance().log(
          QStringLiteral("AudioEngine"), QStringLiteral("GraphChanged"),
          QStringLiteral("Info"),
          QString("Audio graph changed: %1Hz/%2f -> %3Hz/%4f")
              .arg(m_lastGraphSampleRate)
              .arg(m_lastGraphBufferFrames)
              .arg(diag.sampleRate)
              .arg(effectiveQuantum),
          QStringLiteral("Device"), QString::fromStdString(diag.deviceName),
          QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)));

      m_lastGraphSampleRate = diag.sampleRate;
      m_lastGraphBufferFrames = effectiveQuantum;
      m_lastDirectModeStatus = curDirect;

      if (diag.sampleRate > 0 && m_deckManager && m_pipeline &&
          (std::abs(m_deckManager->graphRate() -
                    static_cast<double>(diag.sampleRate)) > 0.5 ||
           std::abs(m_pipeline->graphSampleRate() -
                    static_cast<double>(diag.sampleRate)) > 0.5)) {
        const double actualSr = static_cast<double>(diag.sampleRate);
        m_deckManager->setGraphRate(actualSr);
        m_pipeline->setGraphSampleRate(actualSr);
        syncUiDspSampleRate(actualSr);
        m_gainSmootherL.configure(actualSr, 15.0);
        m_gainSmootherR.configure(actualSr, 15.0);
        emit graphSampleRateChanged(actualSr);
      } else if (m_pipeline && effectiveQuantum > 0) {
        m_pipeline->prepareTruePeakDetector(
            m_pipeline->graphSampleRate(),
            std::max<size_t>(
                effectiveQuantum,
                engine::pipeline::AudioPipeline::MAX_LEVEL1_FRAMES));
      }
      emit diagnosticsChanged();
    }

    // 2. Aggregated PipeWire XRUN reporting (§6)
    if (diag.xrunCount > m_lastReportedXruns) {
      m_pendingXrunDelta += (diag.xrunCount - m_lastReportedXruns);
      m_lastReportedXruns = diag.xrunCount;
    }
    const auto now = std::chrono::steady_clock::now();
    if (m_pendingXrunDelta > 0 &&
        std::chrono::duration<double, std::milli>(now - m_lastXrunLogTime)
                .count() >= 1000.0) {
      const uint64_t delta = m_pendingXrunDelta;
      m_pendingXrunDelta = 0;
      m_lastXrunLogTime = now;

      QJsonObject det;
      const bool isJack = (m_activeAudioBackend == QStringLiteral("JACK"));
      det.insert(QStringLiteral("source"),
                 isJack ? QStringLiteral("jack_report")
                        : QStringLiteral("pipewire_report"));
      det.insert(QStringLiteral("backend"), m_activeAudioBackend);
      det.insert(QStringLiteral("xrun_delta"), static_cast<qint64>(delta));
      det.insert(QStringLiteral("xrun_total"),
                 static_cast<qint64>(diag.xrunCount));
      det.insert(QStringLiteral("sample_rate_hz"),
                 static_cast<int>(diag.sampleRate));
      det.insert(QStringLiteral("quantum"), static_cast<int>(effectiveQuantum));
      det.insert(QStringLiteral("device"),
                 QString::fromStdString(diag.deviceName));
      if (m_deckManager) {
        det.insert(QStringLiteral("deck"),
                   QString(m_deckManager->activeDeckId()));
      }

      log::LogService::instance().log(
          QStringLiteral("AudioEngine"), QStringLiteral("XRUN"),
          QStringLiteral("Warning"),
          QString("Detected %1 %2 XRUN(s) (total: %3)")
              .arg(delta)
              .arg(m_activeAudioBackend)
              .arg(diag.xrunCount),
          QStringLiteral("Device"), QString::fromStdString(diag.deviceName),
          QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
          QString(), QString(), log::ErrorCode::AudioXrunDetected, 0.0);
    }
  }

  // 3. DecoderWorker buffer underrun separation (§6)
  if (m_deckManager) {
    const std::array<char, 4> deckIds{'A', 'B', 'C', 'D'};
    for (size_t i = 0; i < deckIds.size(); ++i) {
      auto *d = m_deckManager->deck(deckIds[i]);
      if (!d)
        continue;
      const uint64_t curUnderruns = d->worker().underrunCount();
      if (curUnderruns > m_lastDeckUnderruns[i]) {
        const uint64_t delta = curUnderruns - m_lastDeckUnderruns[i];
        m_lastDeckUnderruns[i] = curUnderruns;
        QJsonObject det;
        det.insert(QStringLiteral("source"),
                   QStringLiteral("decoder_underrun"));
        det.insert(QStringLiteral("deck"), QString(deckIds[i]));
        det.insert(QStringLiteral("underrun_delta"),
                   static_cast<qint64>(delta));
        det.insert(QStringLiteral("underrun_total"),
                   static_cast<qint64>(curUnderruns));
        det.insert(QStringLiteral("path"),
                   QString::fromStdString(d->trackInfo().path));
        det.insert(QStringLiteral("session_id"),
                   log::LogService::instance().sessionId());

        QJsonArray snapArr;
        engine::decoder::UnderrunSnapshot uSnap{};
        while (d->worker().popUnderrunSnapshot(uSnap)) {
          QJsonObject sObj;
          sObj.insert(QStringLiteral("steady_ns"),
                      static_cast<qint64>(uSnap.steadyNs));
          sObj.insert(QStringLiteral("underrun_total"),
                      static_cast<qint64>(uSnap.underrunTotal));
          sObj.insert(QStringLiteral("request_id"),
                      static_cast<qint64>(uSnap.requestId));
          sObj.insert(QStringLiteral("active_request_id"),
                      static_cast<qint64>(uSnap.activeRequestId));
          sObj.insert(QStringLiteral("open_seq"),
                      static_cast<qint64>(uSnap.openSeq));
          sObj.insert(QStringLiteral("eof_epoch"),
                      static_cast<qint64>(uSnap.eofEpoch));
          sObj.insert(QStringLiteral("open_phase"),
                      static_cast<int>(uSnap.openPhase));
          sObj.insert(QStringLiteral("is_open_entry"), uSnap.isOpenAtEntry);
          sObj.insert(QStringLiteral("is_playing_entry"),
                      uSnap.isPlayingAtEntry);
          sObj.insert(QStringLiteral("is_eof_check"), uSnap.isEofAtCheck);
          sObj.insert(QStringLiteral("is_open_underrun"),
                      uSnap.isOpenAtUnderrun);
          sObj.insert(QStringLiteral("is_playing_underrun"),
                      uSnap.isPlayingAtUnderrun);
          sObj.insert(QStringLiteral("ring_capacity_frames"),
                      static_cast<qint64>(uSnap.ringCapacityFrames));
          sObj.insert(QStringLiteral("ring_avail_frames"),
                      static_cast<qint64>(uSnap.ringAvailBeforeRead));
          const double gRate =
              (m_lastGraphSampleRate > 0.0) ? m_lastGraphSampleRate : 48000.0;
          sObj.insert(
              QStringLiteral("ring_avail_ms"),
              (static_cast<double>(uSnap.ringAvailBeforeRead) * 1000.0) /
                  gRate);
          sObj.insert(QStringLiteral("requested_frames"),
                      static_cast<qint64>(uSnap.requestedFrames));
          sObj.insert(QStringLiteral("read_frames"),
                      static_cast<qint64>(uSnap.readFrames));
          snapArr.append(sObj);
        }
        det.insert(QStringLiteral("underrun_snapshots"), snapArr);
        det.insert(
            QStringLiteral("snapshot_dropped"),
            static_cast<qint64>(d->worker().underrunSnapshotDropCount()));

        const auto openSnap = d->worker().readOpenTransitionSnapshot();
        if (openSnap.valid) {
          QJsonObject ot;
          ot.insert(QStringLiteral("open_seq"),
                    static_cast<qint64>(openSnap.openSeq));
          ot.insert(QStringLiteral("request_id"),
                    static_cast<qint64>(openSnap.requestId));
          ot.insert(QStringLiteral("open_requested_ns"),
                    static_cast<qint64>(openSnap.openRequestedNs));
          ot.insert(QStringLiteral("eof_cleared_ns"),
                    static_cast<qint64>(openSnap.eofClearedNs));
          ot.insert(QStringLiteral("playing_cleared_ns"),
                    static_cast<qint64>(openSnap.playingClearedNs));
          ot.insert(QStringLiteral("eof_to_play_cleared_ms"),
                    static_cast<double>(std::max<int64_t>(
                        0, openSnap.playingClearedNs - openSnap.eofClearedNs)) /
                        1e6);
          ot.insert(QStringLiteral("open_complete_ns"),
                    static_cast<qint64>(openSnap.openCompleteNs));
          ot.insert(QStringLiteral("play_requested_ns"),
                    static_cast<qint64>(openSnap.playRequestedNs));
          ot.insert(QStringLiteral("prefill_ring_frames"),
                    static_cast<qint64>(openSnap.prefillRingAvailAfter));
          det.insert(QStringLiteral("last_open_transition"), ot);
        }

        const auto perf = d->worker().readDecodePerfStats();
        QJsonObject pf;
        pf.insert(QStringLiteral("max_chunk_total_ms"),
                  static_cast<double>(perf.maxChunkTotalNs) / 1e6);
        pf.insert(QStringLiteral("max_read_frames_ms"),
                  static_cast<double>(perf.maxReadFramesNs) / 1e6);
        pf.insert(QStringLiteral("max_file_read_packet_ms"),
                  static_cast<double>(perf.maxFileReadPacketNs) / 1e6);
        pf.insert(QStringLiteral("max_resample_ms"),
                  static_cast<double>(perf.maxResampleNs) / 1e6);
        pf.insert(QStringLiteral("max_worker_iter_interval_ms"),
                  static_cast<double>(perf.maxWorkerIterIntervalNs) / 1e6);
        pf.insert(QStringLiteral("total_chunks_decoded"),
                  static_cast<qint64>(perf.totalChunksDecoded));
        det.insert(QStringLiteral("decoder_perf"), pf);

        if (m_audioOutput) {
          const auto diag = m_audioOutput->diagnostics();
          QJsonObject cb;
          cb.insert(QStringLiteral("expected_period_ms"),
                    static_cast<double>(diag.expectedPeriodNs) / 1e6);
          cb.insert(QStringLiteral("last_cb_duration_ms"),
                    static_cast<double>(diag.lastCallbackDurationNs) / 1e6);
          cb.insert(QStringLiteral("max_cb_duration_ms"),
                    static_cast<double>(diag.maxCallbackDurationNs) / 1e6);
          cb.insert(QStringLiteral("last_sched_jitter_ms"),
                    static_cast<double>(diag.lastSchedJitterNs) / 1e6);
          cb.insert(QStringLiteral("max_abs_sched_jitter_ms"),
                    static_cast<double>(diag.maxAbsSchedJitterNs) / 1e6);
          det.insert(QStringLiteral("audio_callback"), cb);
        }

        log::LogService::instance().log(
            QStringLiteral("AudioEngine"), QStringLiteral("Underrun"),
            QStringLiteral("Warning"),
            QString("Deck %1 decoder ring-buffer underrun (+%2, total: %3)")
                .arg(deckIds[i])
                .arg(delta)
                .arg(curUnderruns),
            QStringLiteral("Deck"), QString(deckIds[i]),
            QString::fromUtf8(
                QJsonDocument(det).toJson(QJsonDocument::Compact)),
            QString(), QString(), log::ErrorCode::DecoderUnderrunDetected, 0.0);
      }
    }
  }

  // 4. Self-monitoring LogService queue overflow (§0 Principle 5)
  const size_t curDropped = log::LogService::instance().droppedLogCount();
  if (curDropped > m_lastDroppedLogCount) {
    const size_t delta = curDropped - m_lastDroppedLogCount;
    m_lastDroppedLogCount = curDropped;
    QJsonObject det;
    det.insert(QStringLiteral("dropped_delta"), static_cast<qint64>(delta));
    det.insert(QStringLiteral("dropped_total"),
               static_cast<qint64>(curDropped));
    log::LogService::instance().log(
        QStringLiteral("System"), QStringLiteral("LogDropped"),
        QStringLiteral("Warning"),
        QString("LogService bounded queue dropped %1 event(s) (total: %2)")
            .arg(delta)
            .arg(curDropped),
        QStringLiteral("System"), QStringLiteral("LogService"),
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
        QString(), QString(), log::ErrorCode::LogQueueOverflow, 0.0);
  }

  // 5 & 6. External Insert DisconnectPolicy::StopPlayback & live graph
  // disconnect/mismatch polling (§8.3)
  pollExternalInsertHealth();
}

void EngineController::pollExternalInsertHealth() {
  if (!m_insertNode) {
    return;
  }

  auto &bridge = m_insertNode->bridge();

  if (bridge.stopPlaybackRequested()) {
    bridge.clearStopPlaybackRequested();
    if (m_deckManager) {
      for (char cid : {'A', 'B', 'C', 'D'}) {
        if (auto *d = m_deckManager->deck(cid)) {
          d->stop();
          emit deckStateChanged(QString(cid));
        }
      }
    }
    log::LogService::instance().log(
        QStringLiteral("ExternalInsert"), QStringLiteral("StopPlaybackPolicy"),
        QStringLiteral("Warning"),
        QStringLiteral("External Insert disconnected with StopPlayback policy: "
                       "stopped active deck playback."),
        QStringLiteral("InsertBridge"),
        QString::fromStdString(bridge.config().clientName),
        QStringLiteral("{}"), QString(), QString(),
        log::ErrorCode::ExternalHostFailed, 0.0);
    emit externalInsertStatusChanged();
    emit diagnosticsChanged();
  }

  if (!m_insertTransport) {
    return;
  }

  const auto st = bridge.state();
  const bool rtDisconnected = bridge.consumeRtDisconnectNotice();
  bool rtMismatchIsRate = false;
  const bool rtMismatch = bridge.consumeRtMismatchNotice(rtMismatchIsRate);

  const bool activeOrConnected =
      engine::insert::ExternalInsertBridge::isOperationalState(st);

  if (rtDisconnected ||
      (activeOrConnected && m_insertTransport->consumeGraphDisconnectEvent())) {
    if (m_calActive) {
      finishHardwareCalibration(false, true);
    }
    bridge.handleDisconnect();
    syncExternalInsertBypassToPipeline(true);
    m_insertStallTicks = 0;
    m_insertXRunHoldTicks = 0;
    log::LogService::instance().log(
        QStringLiteral("ExternalInsert"), QStringLiteral("GraphDisconnect"),
        QStringLiteral("Warning"), QString::fromStdString(bridge.lastError()),
        QStringLiteral("InsertBridge"),
        QString::fromStdString(bridge.config().clientName),
        QStringLiteral("{}"), QString(), QString(),
        log::ErrorCode::ExternalHostFailed, 0.0);
    emit externalInsertStatusChanged();
    emit diagnosticsChanged();
  } else if (rtMismatch ||
             (activeOrConnected && (m_insertTransport->hasRateMismatch() ||
                                    m_insertTransport->hasBufferMismatch()))) {
    if (m_calActive) {
      finishHardwareCalibration(false, true);
    }
    const bool isRate =
        rtMismatch ? rtMismatchIsRate : m_insertTransport->hasRateMismatch();
    const auto diag = m_insertTransport->diagnostics();
    const std::string detail =
        diag.errorDetail.empty()
            ? (isRate
                   ? (m_activeAudioBackend.toStdString() +
                      " insert sample rate mismatch (actual=" +
                      std::to_string(diag.negotiatedSendRate) +
                      " Hz, expected=" +
                      std::to_string(
                          static_cast<uint32_t>(bridge.config().sampleRate)) +
                      " Hz)")
                   : (m_activeAudioBackend.toStdString() +
                      " insert buffer quantum mismatch (actual=" +
                      std::to_string(diag.negotiatedQuantum) +
                      " frames, expected=" +
                      std::to_string(bridge.config().bufferSize) + " frames)"))
            : diag.errorDetail;
    bridge.handleTransportMismatch(
        isRate ? engine::insert::InsertState::RateMismatch
               : engine::insert::InsertState::BufferMismatch,
        detail);
    syncExternalInsertBypassToPipeline(true);
    m_insertStallTicks = 0;
    m_insertXRunHoldTicks = 0;
    log::LogService::instance().log(
        QStringLiteral("ExternalInsert"),
        isRate ? QStringLiteral("RateMismatch")
               : QStringLiteral("BufferMismatch"),
        QStringLiteral("Warning"), QString::fromStdString(detail),
        QStringLiteral("InsertBridge"),
        QString::fromStdString(bridge.config().clientName),
        QStringLiteral("{}"), QString(), QString(),
        log::ErrorCode::ExternalHostFailed, 0.0);
    emit externalInsertStatusChanged();
    emit diagnosticsChanged();
  } else if (activeOrConnected && m_insertTransport->isConnected()) {
    const auto diag = m_insertTransport->diagnostics();
    if (m_insertAnomalyLogCooldownTicks > 0) {
      --m_insertAnomalyLogCooldownTicks;
    }

    bool anomalyActive = false;
    std::string anomalyDetail;

    // 1. Detect new transport XRUNs / underruns / return-ring overflows
    const bool newOverflow =
        (diag.returnRingOverflowCount > m_lastObservedReturnOverflows);
    const bool newXRun = (diag.xrunOrUnderruns > m_lastObservedTransportXRuns);
    if (newOverflow || newXRun) {
      m_lastObservedReturnOverflows = diag.returnRingOverflowCount;
      m_lastObservedTransportXRuns = diag.xrunOrUnderruns;
      anomalyActive = true;
      if (newOverflow) {
        anomalyDetail =
            "Return ring overflow detected (overflows=" +
            std::to_string(diag.returnRingOverflowCount) +
            ", buffered=" + std::to_string(diag.returnRingBufferedFrames) +
            " fr)";
      } else {
        anomalyDetail = "Transport XRUN / dropout detected (xruns=" +
                        std::to_string(diag.xrunOrUnderruns) + ")";
      }
    }

    // 2. Detect abnormal return-ring backlog accumulation on live transports
    if (!diag.simulationMode && diag.returnRingCapacityFrames > 0) {
      const uint32_t expectedBuf = std::max<uint32_t>(
          256u, static_cast<uint32_t>(bridge.config().bufferSize));
      const uint32_t backlogThreshold =
          std::min<uint32_t>(diag.returnRingCapacityFrames / 2u,
                             std::max<uint32_t>(expectedBuf * 6u, 4096u));
      if (diag.returnRingBufferedFrames > backlogThreshold) {
        anomalyActive = true;
        anomalyDetail = "Abnormal return ring backlog (" +
                        std::to_string(diag.returnRingBufferedFrames) + " / " +
                        std::to_string(diag.returnRingCapacityFrames) +
                        " frames)";
      }
    }

    // 3. Detect return callback stall while Audio Thread keeps sending blocks
    if (!diag.simulationMode) {
      const bool sendAdvanced =
          (diag.sendBlocksWritten > m_lastObservedInsertSendBlocks);
      const bool returnAdvanced =
          (diag.transportReturnCallbacks > m_lastObservedInsertReturnCallbacks);
      m_lastObservedInsertSendBlocks = diag.sendBlocksWritten;
      m_lastObservedInsertReturnCallbacks = diag.transportReturnCallbacks;
      if (sendAdvanced && !returnAdvanced) {
        ++m_insertStallTicks;
      } else if (returnAdvanced) {
        m_insertStallTicks = 0;
      }
      if (m_insertStallTicks >= 30) { // ~1 second without return callbacks
        anomalyActive = true;
        anomalyDetail =
            "External insert return stream stalled (no return callbacks)";
      }
    }

    if (anomalyActive) {
      m_insertXRunHoldTicks = 90; // Hold warning visibly for ~3s after recovery
      bridge.recordTransportAnomaly(static_cast<uint32_t>(std::min<uint64_t>(
                                        diag.xrunOrUnderruns, UINT32_MAX)),
                                    anomalyDetail);
      if (m_insertAnomalyLogCooldownTicks == 0) {
        m_insertAnomalyLogCooldownTicks = 30; // Rate-limit to ~1 log/sec
        log::LogService::instance().log(
            QStringLiteral("ExternalInsert"),
            QStringLiteral("TransportAnomaly"), QStringLiteral("Warning"),
            QString::fromStdString(anomalyDetail),
            QStringLiteral("InsertBridge"),
            QString::fromStdString(bridge.config().clientName));
      }
    } else if (st == engine::insert::InsertState::XRun) {
      if (m_insertXRunHoldTicks > 0) {
        --m_insertXRunHoldTicks;
      }
      if (m_insertXRunHoldTicks == 0) {
        bridge.clearXRunState();
      }
    }
  }

  const int polledSt = static_cast<int>(bridge.state());
  const uint32_t polledXRuns = bridge.xrunCount();
  const QString polledWarn = externalInsertHealthWarning();
  if (polledSt != m_lastPolledInsertState ||
      polledXRuns != m_lastPolledInsertXRuns ||
      polledWarn != m_lastPolledInsertWarning) {
    m_lastPolledInsertState = polledSt;
    m_lastPolledInsertXRuns = polledXRuns;
    m_lastPolledInsertWarning = polledWarn;
    emit externalInsertStatusChanged();
    emit diagnosticsChanged();
  }
}

void EngineController::copyToClipboard(const QString &text) {
  if (auto *cb = QGuiApplication::clipboard()) {
    cb->setText(text);
  }
}

void EngineController::commitDspParameterChange(const QString &dspNode,
                                                const QVariantMap &beforeMap,
                                                const QVariantMap &afterMap,
                                                const QString &trigger) {
  QJsonObject det;
  det.insert(QStringLiteral("dsp_node"), dspNode);
  det.insert(QStringLiteral("trigger"), trigger);
  det.insert(QStringLiteral("before"), QJsonObject::fromVariantMap(beforeMap));
  det.insert(QStringLiteral("after"), QJsonObject::fromVariantMap(afterMap));

  log::LogService::instance().log(
      QStringLiteral("DSP"), QStringLiteral("ParameterChange"),
      QStringLiteral("Success"),
      QString("Updated %1 parameters (trigger: %2)").arg(dspNode, trigger),
      QStringLiteral("DSPNode"), dspNode,
      QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)));
}

QString EngineController::activeDeckId() const {
  if (!m_deckManager)
    return "A";
  return QString(m_deckManager->activeDeckId());
}

double EngineController::graphSampleRate() const {
  if (!m_deckManager)
    return 48000.0;
  return m_deckManager->graphRate();
}

int EngineController::switchingMode() const {
  return m_switchingMode.load(std::memory_order_relaxed);
}

int EngineController::outputRoutingMode() const {
  return m_outputRoutingMode.load(std::memory_order_relaxed);
}

bool EngineController::globalDspBypass() const {
  return m_globalDspBypass.load(std::memory_order_relaxed);
}

double EngineController::masterGain() const {
  return m_masterGain.load(std::memory_order_relaxed);
}

double EngineController::masterGainL() const {
  return m_masterGainL.load(std::memory_order_relaxed);
}

double EngineController::masterGainR() const {
  return m_masterGainR.load(std::memory_order_relaxed);
}

double EngineController::masterBalance() const {
  return m_masterBalance.load(std::memory_order_relaxed);
}

bool EngineController::isMasterMute() const {
  return m_masterMute.load(std::memory_order_relaxed);
}

bool EngineController::isMasterMuteL() const {
  return m_masterMuteL.load(std::memory_order_relaxed);
}

bool EngineController::isMasterMuteR() const {
  return m_masterMuteR.load(std::memory_order_relaxed);
}

bool EngineController::isMonitorDimEnabled() const {
  return m_pipeline ? m_pipeline->monitorDimEnabled() : false;
}

double EngineController::masterPeakL() const {
  return m_pipeline ? m_pipeline->masterPeakL() : 0.0;
}

double EngineController::masterPeakR() const {
  return m_pipeline ? m_pipeline->masterPeakR() : 0.0;
}

double EngineController::masterTruePeakL() const {
  return m_pipeline ? m_pipeline->masterTruePeakL() : 0.0;
}

double EngineController::masterTruePeakR() const {
  return m_pipeline ? m_pipeline->masterTruePeakR() : 0.0;
}

double EngineController::masterTruePeakHoldL() const {
  return m_pipeline ? m_pipeline->masterTruePeakHoldL() : 0.0;
}

double EngineController::masterTruePeakHoldR() const {
  return m_pipeline ? m_pipeline->masterTruePeakHoldR() : 0.0;
}

double EngineController::preDspPeakL() const {
  return m_pipeline ? m_pipeline->preDspPeakL() : 0.0;
}

double EngineController::preDspPeakR() const {
  return m_pipeline ? m_pipeline->preDspPeakR() : 0.0;
}

double EngineController::preDspRmsL() const {
  return m_pipeline ? m_pipeline->preDspRmsL() : 0.0;
}

double EngineController::preDspRmsR() const {
  return m_pipeline ? m_pipeline->preDspRmsR() : 0.0;
}

double EngineController::renderTapPeakL() const {
  return m_pipeline ? m_pipeline->currentTelemetry().renderTapPeakL : 0.0;
}

double EngineController::renderTapPeakR() const {
  return m_pipeline ? m_pipeline->currentTelemetry().renderTapPeakR : 0.0;
}

double EngineController::masterRmsL() const {
  return m_pipeline ? m_pipeline->masterRmsL() : 0.0;
}

double EngineController::masterRmsR() const {
  return m_pipeline ? m_pipeline->masterRmsR() : 0.0;
}

bool EngineController::masterClipped() const {
  return m_pipeline ? m_pipeline->masterClipped() : false;
}

double EngineController::masterHeadroomDb() const {
  double peak = std::max(masterPeakL(), masterPeakR());
  if (peak <= 0.000001)
    return 96.0;
  return -20.0 * std::log10(peak);
}

int EngineController::xrunCount() const {
  if (!m_audioOutput)
    return 0;
  return static_cast<int>(m_audioOutput->diagnostics().xrunCount);
}

bool EngineController::isDirectMode() const {
  if (!m_audioOutput)
    return false;
  return m_audioOutput->diagnostics().isDirectMode;
}

double EngineController::lastRenegotiationSilenceMs() const noexcept {
  return m_audioOutput ? m_audioOutput->lastRenegotiationSilenceMs() : 0.0;
}

bool EngineController::shouldHoldForDirectRateChange(char targetDeckId) const {
  if (!m_deckManager || !m_audioOutput || !isAudioOutputRunningLive()) {
    return false;
  }
  if (!m_directModeEnabled.load(std::memory_order_acquire)) {
    return false;
  }
  const auto *tgt = m_deckManager->deck(targetDeckId);
  if (!tgt || !tgt->isOpen()) {
    return false;
  }
  const double targetRateD = tgt->trackInfo().sampleRate;
  if (targetRateD <= 0.0) {
    return false;
  }
  const uint32_t targetRate = static_cast<uint32_t>(std::llround(targetRateD));
  const uint32_t currentRequested =
      m_audioOutput->diagnostics().requestedSampleRate;
  return (targetRate != currentRequested) ||
         (std::abs(m_deckManager->graphRate() - targetRateD) > 0.5);
}

uint32_t EngineController::beginTransportFadeOutHold(char deckId,
                                                     int timeoutMs) {
  if (!m_deckManager || m_deckManager->activeDeckId() != deckId) {
    return 0;
  }
  auto *d = m_deckManager->deck(deckId);
  const auto phase = m_deckManager->transitionPhase();
  const bool needFade =
      (d && d->isPlaying()) ||
      (phase != engine::deck::DeckManager::TransitionPhase::Idle);
  if (!needFade) {
    return 0;
  }
  const uint32_t seq = m_deckManager->requestTransportFadeOutHold();
  if (seq != 0 && isAudioOutputRunningLive()) {
    const auto start = std::chrono::steady_clock::now();
    while (!m_deckManager->isHoldReady(seq)) {
      const auto elapsedMs =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - start)
              .count();
      if (elapsedMs >= timeoutMs) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  return seq;
}

void EngineController::followActiveDeckSampleRateIfDirectMode() {
  if (!m_deckManager || !m_audioOutput)
    return;
  const bool directOn = m_directModeEnabled.load(std::memory_order_acquire);
  double targetRateD = m_fixedGraphSampleRate.load(std::memory_order_relaxed);
  if (targetRateD <= 0.0)
    targetRateD = 48000.0;
  if (directOn) {
    auto *active = m_deckManager->activeDeck();
    if (!active || !active->isOpen() || active->trackInfo().sampleRate <= 0.0) {
      m_deckManager->releaseActiveHoldIfAny();
      return;
    }
    targetRateD = active->trackInfo().sampleRate;
  }

  const uint32_t targetRate = static_cast<uint32_t>(std::llround(targetRateD));
  const uint32_t currentRequested =
      m_audioOutput->diagnostics().requestedSampleRate;
  if (targetRate > 0 &&
      (targetRate != currentRequested ||
       std::abs(m_deckManager->graphRate() - targetRateD) > 0.5)) {
    bool deferred = false;
    bool deferTimeout = false;
    double waitMs = 0.0;
    uint32_t holdSeq = 0;

    if (isAudioOutputRunningLive()) {
      holdSeq = m_deckManager->activeHoldSeq();
      if (holdSeq == 0 && m_deckManager->needsFadeOutOrWaitBeforeRateChange()) {
        holdSeq = m_deckManager->requestHoldAtZero();
      }
      if (holdSeq != 0) {
        const auto waitStart = std::chrono::steady_clock::now();
        while (!m_deckManager->isHoldReady(holdSeq)) {
          const double elapsed =
              std::chrono::duration<double, std::milli>(
                  std::chrono::steady_clock::now() - waitStart)
                  .count();
          if (elapsed >= 100.0) {
            deferTimeout = true;
            waitMs = elapsed;
            break;
          }
          std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
        if (!deferTimeout) {
          waitMs = std::chrono::duration<double, std::milli>(
                       std::chrono::steady_clock::now() - waitStart)
                       .count();
          deferred = true;
        }
      }
    } else {
      m_deckManager->releaseActiveHoldIfAny();
    }

    double silenceMs = 0.0;
    const bool ok =
        m_audioControlManager
            ? m_audioControlManager->renegotiateSampleRate(targetRate,
                                                           silenceMs)
            : m_audioOutput->renegotiateSampleRate(targetRate, silenceMs);
    const auto postDiag = m_audioOutput->diagnostics();
    const double actualRateD = (postDiag.sampleRate > 0)
                                   ? static_cast<double>(postDiag.sampleRate)
                                   : targetRateD;
    m_deckManager->setGraphRate(actualRateD);
    if (holdSeq != 0) {
      m_deckManager->releaseRateChangeHold(holdSeq);
    } else {
      m_deckManager->armDeclickFadeInIfIdle();
    }
    if (m_pipeline) {
      m_pipeline->setGraphSampleRate(actualRateD);
    }
    syncUiDspSampleRate(actualRateD);
    m_gainSmootherL.configure(actualRateD, 15.0);
    m_gainSmootherR.configure(actualRateD, 15.0);
    if (m_insertNode) {
      const auto st = m_insertNode->bridge().state();
      if (engine::insert::ExternalInsertBridge::isOperationalState(st) &&
          std::abs(m_insertNode->bridge().config().sampleRate - actualRateD) >
              0.5) {
        m_insertNode->bridge().handleTransportMismatch(
            engine::insert::InsertState::RateMismatch,
            "Sample rate mismatch after graph rate change");
        syncExternalInsertBypassToPipeline(true);
        emit externalInsertStatusChanged();
      }
    }
    emit graphSampleRateChanged(actualRateD);
    emit diagnosticsChanged();
    const bool followed = (std::abs(actualRateD - targetRateD) <= 0.5);
    QJsonObject det;
    det.insert(QStringLiteral("backend"), m_activeAudioBackend);
    det.insert(QStringLiteral("target_rate"), static_cast<qint64>(targetRate));
    det.insert(QStringLiteral("actual_rate"),
               static_cast<qint64>(std::llround(actualRateD)));
    det.insert(QStringLiteral("silence_ms"), silenceMs);
    det.insert(QStringLiteral("direct_mode"), directOn);
    det.insert(QStringLiteral("deferred"), deferred);
    det.insert(QStringLiteral("wait_ms"), waitMs);
    if (deferTimeout) {
      det.insert(QStringLiteral("defer_timeout"), true);
    }
    QString msg;
    if (deferTimeout) {
      msg = QString("Direct Mode rate switch request %1 Hz -> active %2 Hz "
                    "(silence: %3 ms, defer timeout after %4 ms)")
                .arg(targetRate)
                .arg(static_cast<uint32_t>(std::llround(actualRateD)))
                .arg(silenceMs, 0, 'f', 2)
                .arg(waitMs, 0, 'f', 2);
    } else if (deferred) {
      msg = QString("Direct Mode rate switch request %1 Hz -> active %2 Hz "
                    "(silence: %3 ms, deferred wait: %4 ms)")
                .arg(targetRate)
                .arg(static_cast<uint32_t>(std::llround(actualRateD)))
                .arg(silenceMs, 0, 'f', 2)
                .arg(waitMs, 0, 'f', 2);
    } else {
      msg = QString("Direct Mode rate switch request %1 Hz -> active %2 Hz "
                    "(silence: %3 ms)")
                .arg(targetRate)
                .arg(static_cast<uint32_t>(std::llround(actualRateD)))
                .arg(silenceMs, 0, 'f', 2);
    }
    log::LogService::instance().log(
        QStringLiteral("AudioEngine"),
        QStringLiteral("DirectModeSampleRateFollow"),
        (ok && followed && !deferTimeout) ? QStringLiteral("Success")
                                          : QStringLiteral("Warning"),
        msg, QStringLiteral("Backend"), m_activeAudioBackend,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)));
  } else {
    m_deckManager->releaseActiveHoldIfAny();
  }
}

bool EngineController::setFixedGraphSampleRate(double sampleRate) {
  if (sampleRate < 8000.0 || sampleRate > 768000.0)
    return false;
  m_fixedGraphSampleRate.store(sampleRate, std::memory_order_relaxed);
  if (SettingsManager::instance().isLoaded() && !m_applyingInitialSettings) {
    SettingsManager::instance().setAudioFixedSampleRate(sampleRate);
  }
  if (m_directModeEnabled.load(std::memory_order_acquire)) {
    // Store fixed rate preference for when Direct Mode is turned off
    emit diagnosticsChanged();
    return true;
  }
  if (!m_deckManager || !m_audioOutput)
    return false;

  const uint32_t targetRate = static_cast<uint32_t>(std::llround(sampleRate));
  double silenceMs = 0.0;
  const bool ok =
      m_audioControlManager
          ? m_audioControlManager->renegotiateSampleRate(targetRate, silenceMs)
          : m_audioOutput->renegotiateSampleRate(targetRate, silenceMs);
  const auto postDiag = m_audioOutput->diagnostics();
  const double actualRate = (postDiag.sampleRate > 0)
                                ? static_cast<double>(postDiag.sampleRate)
                                : sampleRate;
  m_deckManager->setGraphRate(actualRate);
  if (m_pipeline) {
    m_pipeline->setGraphSampleRate(actualRate);
  }
  syncUiDspSampleRate(actualRate);
  m_gainSmootherL.configure(actualRate, 15.0);
  m_gainSmootherR.configure(actualRate, 15.0);
  if (m_insertNode) {
    const auto st = m_insertNode->bridge().state();
    if (engine::insert::ExternalInsertBridge::isOperationalState(st) &&
        std::abs(m_insertNode->bridge().config().sampleRate - actualRate) >
            0.5) {
      m_insertNode->bridge().handleTransportMismatch(
          engine::insert::InsertState::RateMismatch,
          "Sample rate mismatch after fixed graph rate change");
      syncExternalInsertBypassToPipeline(true);
      emit externalInsertStatusChanged();
    }
  }
  emit graphSampleRateChanged(actualRate);
  emit diagnosticsChanged();
  const bool matched = (std::abs(actualRate - sampleRate) <= 0.5);
  log::LogService::instance().log(
      QStringLiteral("AudioEngine"), QStringLiteral("FixedSampleRateChange"),
      (ok && matched) ? QStringLiteral("Success") : QStringLiteral("Warning"),
      QString("Fixed graph sample rate set to %1 Hz -> active %2 Hz (silence: "
              "%3 ms)")
          .arg(targetRate)
          .arg(static_cast<uint32_t>(std::llround(actualRate)))
          .arg(silenceMs, 0, 'f', 2),
      QStringLiteral("Backend"), m_activeAudioBackend);
  return ok && matched;
}

QVariantMap EngineController::getAudioCapabilities() const {
  QVariantMap root;
  using engine::backend::CapabilityAvailability;
  auto capStr = [](CapabilityAvailability c) -> QString {
    return QString::fromUtf8(engine::backend::capabilityAvailabilityName(c));
  };

  if (!m_audioOutput || !m_audioControlManager) {
    root["backend"] = QStringLiteral("PipeWire");
    root["directMode"] = capStr(CapabilityAvailability::Unsupported);
    root["sampleRateFollowing"] = capStr(CapabilityAvailability::Unsupported);
    root["exclusiveAccess"] = capStr(CapabilityAvailability::Unsupported);
    root["hardwareBitPerfect"] = capStr(CapabilityAvailability::Unsupported);
    root["deviceSwitching"] = capStr(CapabilityAvailability::Unsupported);
    root["latencyControl"] = capStr(CapabilityAvailability::Unsupported);
    root["formatSelection"] = capStr(CapabilityAvailability::Unsupported);
    root["externalInsert"] = capStr(CapabilityAvailability::Supported);
    root["offlineRender"] = capStr(CapabilityAvailability::Supported);
    return root;
  }

  const auto capReport = m_audioControlManager->queryCapabilities(
      m_audioOutput->isOfflineSimulationMode(), m_audioOutput->isInitialized());
  const auto diag = m_audioControlManager->diagnostics();

  root["backend"] = QString::fromStdString(capReport.backendName);
  root["directMode"] = capStr(capReport.directMode);
  root["sampleRateFollowing"] = capStr(capReport.sampleRateFollowing);
  root["exclusiveAccess"] = capStr(capReport.exclusiveAccess);
  root["hardwareBitPerfect"] = capStr(capReport.hardwareBitPerfect);
  root["deviceSwitching"] = capStr(capReport.deviceSwitching);
  root["latencyControl"] = capStr(capReport.latencyControl);
  root["formatSelection"] = capStr(capReport.formatSelection);
  root["externalInsert"] = capStr(capReport.externalInsert);
  root["offlineRender"] = capStr(capReport.offlineRender);
  QVariantMap reasons;
  reasons["directMode"] = QString::fromStdString(capReport.directModeReason);
  reasons["sampleRateFollowing"] =
      QString::fromStdString(capReport.sampleRateFollowingReason);
  reasons["exclusiveAccess"] =
      QString::fromStdString(capReport.exclusiveAccessReason);
  reasons["hardwareBitPerfect"] =
      QString::fromStdString(capReport.hardwareBitPerfectReason);
  reasons["deviceSwitching"] =
      QString::fromStdString(capReport.deviceSwitchingReason);
  reasons["latencyControl"] =
      QString::fromStdString(capReport.latencyControlReason);
  reasons["formatSelection"] =
      QString::fromStdString(capReport.formatSelectionReason);
  root["reasons"] = reasons;
  root["negotiatedSampleRate"] = static_cast<int>(diag.sampleRate);
  root["requestedSampleRate"] = static_cast<int>(diag.requestedSampleRate);
  root["negotiatedQuantum"] = static_cast<int>(
      diag.negotiatedQuantum > 0 ? diag.negotiatedQuantum : diag.bufferFrames);
  root["formatName"] = QString::fromStdString(diag.formatName);
  root["deviceName"] = QString::fromStdString(diag.deviceName);
  root["targetDeviceId"] = QString::fromStdString(diag.targetDeviceId);
  root["liveDitherEnabled"] = isLiveDitherEnabled();
  return root;
}

QVariantList EngineController::enumerateOutputDevices() const {
  QVariantList list;
  if (!m_audioControlManager)
    return list;
  const auto devices = m_audioControlManager->enumerateOutputDevices();
  for (const auto &d : devices) {
    QVariantMap m;
    m["nodeId"] = static_cast<int>(d.nodeId);
    m["name"] = QString::fromStdString(d.name);
    m["description"] = QString::fromStdString(d.description);
    m["mediaClass"] = QString::fromStdString(d.mediaClass);
    m["isDefault"] = d.isDefault;
    m["sampleRate"] = static_cast<int>(d.sampleRate);
    m["channels"] = static_cast<int>(d.channels);
    m["nativeFormat"] =
        QString::fromUtf8(engine::backend::outputPcmFormatName(d.nativeFormat));
    list.append(m);
  }
  return list;
}

bool EngineController::selectOutputDevice(const QString &deviceIdOrName) {
  if (!m_audioControlManager)
    return false;
  std::string errMsg;
  const bool ok = m_audioControlManager->selectOutputDevice(
      deviceIdOrName.toStdString(), &errMsg);
  if (!ok) {
    log::LogService::instance().log(
        QStringLiteral("AudioEngine"), QStringLiteral("SwitchOutputDevice"),
        QStringLiteral("Failed"), QString::fromStdString(errMsg),
        QStringLiteral("Device"), deviceIdOrName, QStringLiteral("{}"),
        QString(), QString(), log::ErrorCode::AudioDeviceSwitchFailed, 0.0);
  } else {
    log::LogService::instance().log(
        QStringLiteral("AudioEngine"), QStringLiteral("SwitchOutputDevice"),
        QStringLiteral("Success"),
        QString("Selected audio output device: %1").arg(deviceIdOrName),
        QStringLiteral("Device"), deviceIdOrName);
    if (SettingsManager::instance().isLoaded() && !m_applyingInitialSettings) {
      SettingsManager::instance().setAudioTargetDevice(deviceIdOrName);
    }
  }
  emit diagnosticsChanged();
  return ok;
}

QString EngineController::currentOutputDevice() const {
  if (!m_audioControlManager)
    return QStringLiteral("default");
  return QString::fromStdString(m_audioControlManager->currentTargetDevice());
}

bool EngineController::setOutputBufferFrames(int bufferFrames) {
  if (!m_audioControlManager || bufferFrames <= 0)
    return false;
  const bool ok = m_audioControlManager->applyLatencySetting(
      static_cast<uint32_t>(bufferFrames), graphSampleRate());
  if (ok && m_pipeline) {
    m_pipeline->prepareTruePeakDetector(
        graphSampleRate(),
        std::max<size_t>(static_cast<size_t>(bufferFrames),
                         engine::pipeline::AudioPipeline::MAX_LEVEL1_FRAMES));
  }
  if (ok && SettingsManager::instance().isLoaded() &&
      !m_applyingInitialSettings) {
    SettingsManager::instance().setAudioBufferFrames(bufferFrames);
  }
  if (ok && m_insertNode) {
    const auto st = m_insertNode->bridge().state();
    if (engine::insert::ExternalInsertBridge::isOperationalState(st) &&
        m_insertNode->bridge().config().bufferSize !=
            static_cast<size_t>(bufferFrames)) {
      m_insertNode->bridge().handleTransportMismatch(
          engine::insert::InsertState::BufferMismatch,
          "Buffer size mismatch after output quantum change");
      syncExternalInsertBypassToPipeline(true);
      emit externalInsertStatusChanged();
    }
  }
  emit diagnosticsChanged();
  return ok;
}

void EngineController::setOutputPcmFormat(const QString &formatName) {
  if (!m_audioControlManager)
    return;
  using engine::backend::OutputPcmFormat;
  const QString upper = formatName.trimmed().toUpper();
  OutputPcmFormat fmt = OutputPcmFormat::F32LE;
  if (upper == "S24_32LE" || upper == "S24_32") {
    fmt = OutputPcmFormat::S24_32LE;
  } else if (upper == "S16LE" || upper == "S16") {
    fmt = OutputPcmFormat::S16LE;
  } else if (upper == "S32LE" || upper == "S32") {
    fmt = OutputPcmFormat::S32LE;
  }
  m_audioControlManager->setPreferredPcmFormat(fmt);
  if (m_pipeline) {
    m_pipeline->invalidateLevel1Measurement();
  }
  if (SettingsManager::instance().isLoaded() && !m_applyingInitialSettings) {
    SettingsManager::instance().setAudioPcmFormat(
        QString::fromUtf8(engine::backend::outputPcmFormatName(fmt)));
  }
  emit diagnosticsChanged();
}

QString EngineController::outputPcmFormat() const {
  if (!m_audioOutput)
    return QStringLiteral("F32LE");
  return QString::fromUtf8(
      engine::backend::outputPcmFormatName(m_audioOutput->negotiatedFormat()));
}

void EngineController::setLiveDitherEnabled(bool enabled) {
  if (m_pipeline) {
    m_pipeline->setLiveDitherEnabled(enabled);
    m_pipeline->invalidateLevel1Measurement();
  }
  if (m_audioOutput) {
    const bool directBypass =
        m_directModeEnabled.load(std::memory_order_acquire);
    m_audioOutput->setDitherActiveState(enabled && !directBypass);
  }
  if (SettingsManager::instance().isLoaded() && !m_applyingInitialSettings) {
    SettingsManager::instance().setLiveDitherEnabled(enabled);
  }
  emit diagnosticsChanged();
}

bool EngineController::isLiveDitherEnabled() const noexcept {
  return m_pipeline ? m_pipeline->liveDitherEnabled() : true;
}

void EngineController::updateSourceBitDepthFromActiveDeck() {
  if (!m_audioOutput || !m_deckManager)
    return;
  const auto *active = m_deckManager->activeDeck();
  uint32_t bits = 24;
  if (active && active->isOpen()) {
    if (const auto meta = active->metadata()) {
      if (meta->bitDepth > 0) {
        bits = meta->bitDepth;
      }
    }
  }
  m_audioOutput->setSourceBitDepth(bits);
}

void EngineController::setDirectModeEnabled(bool enabled) {
  const bool prev =
      m_directModeEnabled.exchange(enabled, std::memory_order_acq_rel);
  if (SettingsManager::instance().isLoaded() && !m_applyingInitialSettings) {
    SettingsManager::instance().setDirectModeDefault(enabled);
  }
  if (prev != enabled) {
    if (m_pipeline) {
      m_pipeline->invalidateLevel1Measurement();
    }
    emit externalInsertStatusChanged();
    emit diagnosticsChanged();
    log::LogService::instance().log(
        QStringLiteral("AudioEngine"), QStringLiteral("DirectModeToggle"),
        QStringLiteral("Success"),
        enabled
            ? QStringLiteral(
                  "Direct Mode enabled (bypass DSP & follow track sample rate)")
            : QStringLiteral("Direct Mode disabled"),
        QStringLiteral("AudioEngine"), QStringLiteral("DirectMode"));
    followActiveDeckSampleRateIfDirectMode();
  }
}

int EngineController::directModeStatus() const {
  if (!m_audioOutput)
    return 0; // Unknown
  return static_cast<int>(m_audioOutput->directModeStatus());
}

int EngineController::bitPerfectStatus() const {
  // 0 = Unknown / Indeterminate, 1 = NotVerified
  // (processing/resampling/dither/truncation active), 2 = Verified
  const auto *dm = m_deckManager.get();
  const auto *active = dm ? dm->activeDeck() : nullptr;
  const bool hasOpenTrack = active && active->isOpen();

  const bool directBypass = m_directModeEnabled.load(std::memory_order_relaxed);
  const auto diag = m_audioOutput ? m_audioOutput->diagnostics()
                                  : engine::backend::StreamDiagnostics{};
  if (!diag.outputFormatLossless) {
    return 1; // Output format quantization loss (e.g. S16LE on >16-bit source)
  }

  const bool formatUsesDither =
      (diag.negotiatedFormat == engine::backend::OutputPcmFormat::S24_32LE ||
       diag.negotiatedFormat == engine::backend::OutputPcmFormat::S16LE);
  if (!directBypass) {
    if (formatUsesDither && m_pipeline && m_pipeline->liveDitherEnabled()) {
      return 1; // TPDF dither active on integer PCM quantization
    }
    if (m_masterMute.load(std::memory_order_relaxed) ||
        m_masterMuteL.load(std::memory_order_relaxed) ||
        m_masterMuteR.load(std::memory_order_relaxed) ||
        std::abs(m_masterBalance.load(std::memory_order_relaxed)) > 1e-6 ||
        (m_pipeline && m_pipeline->monitorDimEnabled()) ||
        std::abs(m_masterGainL.load(std::memory_order_relaxed) - 1.0) > 1e-6 ||
        std::abs(m_masterGainR.load(std::memory_order_relaxed) - 1.0) > 1e-6 ||
        (active && std::abs(active->levelMatchGainDb()) > 1e-4)) {
      return 1;
    }

    const int routeMode = m_outputRoutingMode.load(std::memory_order_relaxed);
    if ((routeMode == 0 &&
         (listeningMuted() || std::abs(listeningVolume() - 1.0) > 1e-6)) ||
        (routeMode == 1 && (renderMonitorMuted() ||
                            std::abs(renderMonitorVolume() - 1.0) > 1e-6))) {
      return 1;
    }

    if (!areAllDspTrimsZero()) {
      return 1; // Non-zero DSP input/output trim alters signal even when DSP is
                // bypassed
    }

    if (!m_globalDspBypass.load(std::memory_order_relaxed)) {
      const bool filterActive =
          !m_filterBypassed.load(std::memory_order_relaxed) &&
          (m_uiFilter.isHpfEnabled() || m_uiFilter.isLpfEnabled());
      const bool insertActive = !isExternalInsertBypassed();
      if (!m_peqBypassed.load(std::memory_order_relaxed) ||
          !m_geqBypassed.load(std::memory_order_relaxed) || filterActive ||
          !m_compBypassed.load(std::memory_order_relaxed) || insertActive ||
          !m_reverbBypassed.load(std::memory_order_relaxed) ||
          !m_limiterBypassed.load(std::memory_order_relaxed)) {
        return 1;
      }

      if (routeMode == 0 &&
          !m_listeningCorrectionBypassed.load(std::memory_order_relaxed)) {
        if (std::abs(m_uiListeningCorrection.preampDb()) > 1e-4) {
          return 1;
        }
        for (size_t b = 0; b < ParametricEQ::BANDS_PER_CHANNEL; ++b) {
          if (m_uiListeningCorrection.leftBand(b).enabled ||
              m_uiListeningCorrection.rightBand(b).enabled) {
            return 1;
          }
        }
      }
    }
  }

  if (hasOpenTrack && active->trackInfo().sampleRate > 0.0 &&
      std::abs(active->trackInfo().sampleRate - graphSampleRate()) > 0.5) {
    return 1;
  }

  const int dmStatus = directModeStatus();
  if (dmStatus == 1) {
    return 1;
  }

  if (!hasOpenTrack) {
    return 0; // Indeterminate: no track loaded to verify
  }

  const uint64_t requiredGen = m_pipeline ? m_pipeline->level1Generation() : 0;
  const auto telem = m_pipeline ? m_pipeline->currentTelemetry()
                                : engine::pipeline::DspTelemetry{};
  const bool level1Lossless =
      m_pipeline && (telem.processedFrameCount > 0) &&
      (telem.level1Generation == requiredGen) &&
      (telem.level1DirectBypassActive == directBypass) &&
      telem.level1SamplesIdentical && telem.level1OutputPcmLossless;
  if (dmStatus == 2 && hasOpenTrack && level1Lossless) {
    return 2;
  }
  if (!directBypass && hasOpenTrack && level1Lossless) {
    return 2; // Level 1 software bit-perfect verified even when Direct Mode is
              // OFF (§3.4)
  }

  return 0;
}

int EngineController::bitPerfectModeState() const {
  // 0 = Unsupported, 1 = Indeterminate, 2 = NotVerified, 3 = Verified, 4 =
  // Direct
  if (!m_audioOutput ||
      m_audioOutput->state() == engine::backend::StreamState::Unconnected ||
      m_audioOutput->state() == engine::backend::StreamState::Error) {
    return 0; // Unsupported
  }
  const int legacy = bitPerfectStatus();
  if (legacy == 1) {
    return 2; // NotVerified
  }
  if (m_pipeline) {
    const uint64_t requiredGen = m_pipeline->level1Generation();
    const auto telem = m_pipeline->currentTelemetry();
    if (telem.processedFrameCount > 0 &&
        telem.level1Generation == requiredGen &&
        (!telem.level1SamplesIdentical || !telem.level1OutputPcmLossless)) {
      return 2; // NotVerified
    }
  }
  if (legacy == 2) {
    return m_directModeEnabled.load(std::memory_order_relaxed) ? 4 : 3;
  }
  if (m_directModeEnabled.load(std::memory_order_relaxed)) {
    // Direct mode requested, backend status is Unknown (offline/indeterminate)
    return 1; // Indeterminate
  }
  return 1; // Indeterminate
}

QString EngineController::bitPerfectModeStateText() const {
  switch (bitPerfectModeState()) {
  case 0:
    return QStringLiteral("Unsupported");
  case 1:
    return QStringLiteral("Indeterminate");
  case 2:
    return QStringLiteral("NotVerified");
  case 3:
    return QStringLiteral("Verified");
  case 4:
    return QStringLiteral("Direct");
  }
  return QStringLiteral("Indeterminate");
}

QVariantMap EngineController::getBitPerfectVerificationReport() const {
  QVariantMap report;
  const int modeState = bitPerfectModeState();
  report["modeState"] = modeState;
  report["modeStateText"] = bitPerfectModeStateText();
  report["legacyStatus"] = bitPerfectStatus();
  const bool trimsZero = areAllDspTrimsZero();
  report["dspTrimsZero"] = trimsZero;
  if (!trimsZero) {
    report["nonZeroTrims"] = getAllDspTrims();
  }

  const uint64_t requiredGen = m_pipeline ? m_pipeline->level1Generation() : 0;
  const auto telem = m_pipeline ? m_pipeline->currentTelemetry()
                                : engine::pipeline::DspTelemetry{};
  const bool level1Fresh =
      telem.processedFrameCount > 0 && telem.level1Generation == requiredGen;
  const bool level1Pass = level1Fresh && telem.level1SamplesIdentical &&
                          telem.level1OutputPcmLossless;
  QVariantMap level1;
  level1["internalSamplesIdentical"] = telem.level1SamplesIdentical;
  level1["outputPcmLossless"] = telem.level1OutputPcmLossless;
  level1["ditherActive"] = telem.level1DitherActive;
  level1["directBypassActive"] = telem.level1DirectBypassActive;
  level1["postPcmMaxAbsDiff"] = telem.level1PostPcmMaxAbsDiff;
  level1["maxAbsDiff"] = telem.level1MaxAbsDiff;
  level1["inputHash"] = static_cast<qulonglong>(telem.level1InputHash);
  level1["outputHash"] = static_cast<qulonglong>(telem.level1OutputHash);
  level1["inputHashHex"] = QStringLiteral("0x%1").arg(
      static_cast<qulonglong>(telem.level1InputHash), 16, 16, QLatin1Char('0'));
  level1["outputHashHex"] = QStringLiteral("0x%1").arg(
      static_cast<qulonglong>(telem.level1OutputHash), 16, 16,
      QLatin1Char('0'));
  level1["hashMatched"] = (telem.processedFrameCount > 0) &&
                          (telem.level1InputHash == telem.level1OutputHash);
  level1["verifiedBlocks"] = static_cast<qulonglong>(
      m_pipeline ? m_pipeline->level1VerifiedBlocks() : 0);
  level1["totalBlocks"] =
      static_cast<qulonglong>(m_pipeline ? m_pipeline->level1TotalBlocks() : 0);
  level1["dspTrimsZero"] = trimsZero;
  level1["status"] = level1Pass
                         ? QStringLiteral("Verified")
                         : (!level1Fresh ? QStringLiteral("Indeterminate")
                                         : QStringLiteral("NotVerified"));
  report["level1"] = level1;

  const auto *dm = m_deckManager.get();
  const auto *active = dm ? dm->activeDeck() : nullptr;
  const bool hasTrack = active && active->isOpen();
  const double trackRate = hasTrack ? active->trackInfo().sampleRate : 0.0;
  const double gRate = graphSampleRate();
  const bool noResample =
      hasTrack && trackRate > 0.0 && std::abs(trackRate - gRate) <= 0.5;
  const auto diag = m_audioOutput ? m_audioOutput->diagnostics()
                                  : engine::backend::StreamDiagnostics{};
  const bool backendOk =
      m_audioOutput &&
      diag.directModeStatus == engine::backend::DirectModeStatus::Active;

  QVariantMap level2;
  level2["backendStatus"] = backendStatusText();
  level2["backendParamsVerified"] = backendOk;
  level2["graphRateMatchesTrack"] = noResample;
  level2["trackSampleRate"] = trackRate;
  level2["graphSampleRate"] = gRate;
  level2["outputFormatLossless"] = diag.outputFormatLossless;
  level2["outputBitDepth"] = static_cast<int>(diag.outputBitDepth);
  level2["ditherActive"] = diag.ditherActive;
  level2["negotiatedFormat"] = QString::fromUtf8(
      engine::backend::outputPcmFormatName(diag.negotiatedFormat));
  level2["requestedRate"] = static_cast<int>(diag.requestedSampleRate);
  level2["actualRate"] = static_cast<int>(diag.sampleRate);
  level2["formatName"] = QString::fromStdString(diag.formatName);
  level2["noResampling"] = noResample;
  level2["status"] = (backendOk && noResample && diag.outputFormatLossless &&
                      !diag.ditherActive && bitPerfectStatus() == 2)
                         ? QStringLiteral("Verified")
                         : ((diag.directModeStatus ==
                                 engine::backend::DirectModeStatus::Disabled ||
                             !diag.outputFormatLossless)
                                ? QStringLiteral("NotVerified")
                                : QStringLiteral("Indeterminate"));
  report["level2"] = level2;

  QVariantMap level3;
  level3["status"] = QStringLiteral("NotVerified");
  level3["unverifiable"] = true;
  level3["externalHardwareCaptureRequired"] = true;
  level3["statusText"] =
      QStringLiteral("Unverifiable (External hardware capture required)");
  level3["message"] = QStringLiteral("Level 3 verification requires external "
                                     "hardware loopback capture comparison.");
  report["level3"] = level3;

  return report;
}

bool EngineController::exportBitPerfectReportToJson(
    const QString &filePath, const QVariantMap &reportSnapshot) const {
  QString targetPath = filePath.trimmed();
  if (targetPath.startsWith(QStringLiteral("file://"))) {
    const QString decoded = QUrl(targetPath).toLocalFile();
    if (!decoded.isEmpty()) {
      targetPath = decoded;
    } else {
      targetPath = QUrl::fromPercentEncoding(targetPath.mid(7).toUtf8());
    }
  }
  if (targetPath.isEmpty()) {
    log::LogService::instance().log(
        QStringLiteral("AudioEngine"), QStringLiteral("ExportBitPerfectReport"),
        QStringLiteral("Failed"),
        QStringLiteral("Export aborted: target file path is empty."),
        QStringLiteral("File"), QString());
    return false;
  }

  const QVariantMap baseReport = reportSnapshot.isEmpty()
                                     ? getBitPerfectVerificationReport()
                                     : reportSnapshot;
  QJsonObject root = QJsonObject::fromVariantMap(baseReport);

  const QDateTime utcNow = QDateTime::currentDateTimeUtc();
  const QDateTime localNow = QDateTime::currentDateTime();
  const int offsetSecs = localNow.offsetFromUtc();
  const char sign = (offsetSecs >= 0) ? '+' : '-';
  const int absSecs = std::abs(offsetSecs);
  const QString offsetStr =
      QStringLiteral("%1%2:%3")
          .arg(sign)
          .arg(absSecs / 3600, 2, 10, QLatin1Char('0'))
          .arg((absSecs % 3600) / 60, 2, 10, QLatin1Char('0'));

  root.insert(QStringLiteral("schemaVersion"), 1);
  root.insert(QStringLiteral("appName"), QStringLiteral("Desk32"));
#ifdef DESK32_APP_VERSION
  root.insert(QStringLiteral("appVersion"), QStringLiteral(DESK32_APP_VERSION));
#else
  root.insert(QStringLiteral("appVersion"), QStringLiteral("0.1.0"));
#endif
#ifdef DESK32_GIT_COMMIT
  root.insert(QStringLiteral("gitCommit"), QStringLiteral(DESK32_GIT_COMMIT));
#endif
#ifdef DESK32_GIT_DIRTY
  root.insert(QStringLiteral("gitDirty"), DESK32_GIT_DIRTY != 0);
#endif
  root.insert(QStringLiteral("exportedUtc"),
              utcNow.toString(Qt::ISODateWithMs));
  root.insert(QStringLiteral("exportedLocal"),
              localNow.toString(Qt::ISODateWithMs));
  root.insert(QStringLiteral("exportedLocalOffset"), offsetStr);
  root.insert(QStringLiteral("audioBackend"), audioBackend());
  root.insert(QStringLiteral("outputDevice"), currentOutputDevice());
  root.insert(QStringLiteral("activeDeckId"), activeDeckId());
  if (m_deckManager) {
    if (const auto *active = m_deckManager->activeDeck()) {
      if (active->isOpen() && !active->trackInfo().path.empty()) {
        root.insert(QStringLiteral("activeTrackPath"),
                    QString::fromStdString(active->trackInfo().path));
      }
    }
  }

  const QFileInfo fi(targetPath);
  if (!QDir().mkpath(fi.absolutePath())) {
    log::LogService::instance().log(
        QStringLiteral("AudioEngine"), QStringLiteral("ExportBitPerfectReport"),
        QStringLiteral("Failed"),
        QStringLiteral("Failed to create directory for Bit-Perfect report: %1")
            .arg(targetPath),
        QStringLiteral("File"), targetPath);
    return false;
  }

  QSaveFile save(targetPath);
  if (!save.open(QIODevice::WriteOnly)) {
    log::LogService::instance().log(
        QStringLiteral("AudioEngine"), QStringLiteral("ExportBitPerfectReport"),
        QStringLiteral("Failed"),
        QStringLiteral(
            "Failed to open file for Bit-Perfect JSON export: %1 (%2)")
            .arg(targetPath, save.errorString()),
        QStringLiteral("File"), targetPath);
    return false;
  }

  const QByteArray jsonBytes =
      QJsonDocument(root).toJson(QJsonDocument::Indented);
  if (save.write(jsonBytes) != jsonBytes.size() || !save.commit()) {
    log::LogService::instance().log(
        QStringLiteral("AudioEngine"), QStringLiteral("ExportBitPerfectReport"),
        QStringLiteral("Failed"),
        QStringLiteral("Failed to write Bit-Perfect JSON report: %1 (%2)")
            .arg(targetPath, save.errorString()),
        QStringLiteral("File"), targetPath);
    return false;
  }

  log::LogService::instance().log(
      QStringLiteral("AudioEngine"), QStringLiteral("ExportBitPerfectReport"),
      QStringLiteral("Success"),
      QStringLiteral("Exported Bit-Perfect verification report JSON (%1)")
          .arg(targetPath),
      QStringLiteral("File"), targetPath);
  return true;
}

void EngineController::checkBitPerfectVerificationTransition() {
  const int modeState = bitPerfectModeState();
  const bool isVerifiedNow = (modeState == 3 || modeState == 4);
  if (!isVerifiedNow) {
    m_lastLoggedBitPerfectModeState = modeState;
    return;
  }

  const auto *dm = m_deckManager.get();
  const auto *active = dm ? dm->activeDeck() : nullptr;
  const bool hasOpenTrack = active && active->isOpen();
  const auto telem = m_pipeline ? m_pipeline->currentTelemetry()
                                : engine::pipeline::DspTelemetry{};
  if (!hasOpenTrack || telem.processedFrameCount == 0) {
    return;
  }

  if (m_lastLoggedBitPerfectModeState == modeState) {
    return;
  }
  m_lastLoggedBitPerfectModeState = modeState;

  const QVariantMap report = getBitPerfectVerificationReport();
  const QString modeText =
      report.value(QStringLiteral("modeStateText")).toString();
  const QVariantMap l1 = report.value(QStringLiteral("level1")).toMap();
  const QVariantMap l2 = report.value(QStringLiteral("level2")).toMap();
  const QString json = QString::fromUtf8(
      QJsonDocument::fromVariant(report).toJson(QJsonDocument::Compact));

  log::LogService::instance().log(
      QStringLiteral("AudioEngine"), QStringLiteral("BitPerfectVerified"),
      QStringLiteral("Success"),
      QString("Bit-Perfect verification entered %1 (L1=%2, %3/%4 blocks, "
              "maxDiff=%5; L2=%6, %7 %8 Hz; L3=Unverifiable)")
          .arg(modeText)
          .arg(l1.value(QStringLiteral("status")).toString())
          .arg(l1.value(QStringLiteral("verifiedBlocks")).toULongLong())
          .arg(l1.value(QStringLiteral("totalBlocks")).toULongLong())
          .arg(l1.value(QStringLiteral("maxAbsDiff")).toDouble(), 0, 'g', 4)
          .arg(l2.value(QStringLiteral("status")).toString())
          .arg(l2.value(QStringLiteral("negotiatedFormat")).toString())
          .arg(l2.value(QStringLiteral("actualRate")).toInt()),
      QStringLiteral("AudioEngine"), QStringLiteral("BitPerfect"), json);
}

int EngineController::backendStatus() const {
  if (!m_audioOutput)
    return 0; // Unconnected
  return static_cast<int>(m_audioOutput->state());
}

QString EngineController::backendStatusText() const {
  if (!m_audioOutput)
    return "Unconnected";
  switch (m_audioOutput->state()) {
  case engine::backend::StreamState::Unconnected:
    return "Unconnected";
  case engine::backend::StreamState::Connecting:
    return "Connecting";
  case engine::backend::StreamState::Paused:
    return "Paused";
  case engine::backend::StreamState::Streaming:
    return "Streaming";
  case engine::backend::StreamState::Error:
    return "Error";
  }
  return "Unknown";
}

double EngineController::compressorGainReductionDb() const {
  if (m_globalDspBypass.load(std::memory_order_relaxed))
    return 0.0;
  return m_pipeline ? m_pipeline->compressorGainReductionDb() : 0.0;
}

double EngineController::limiterGainReductionDb() const {
  if (m_globalDspBypass.load(std::memory_order_relaxed))
    return 0.0;
  return m_pipeline ? m_pipeline->limiterGainReductionDb() : 0.0;
}

int EngineController::limiterLatencyFrames() const {
  if (m_globalDspBypass.load(std::memory_order_relaxed))
    return 0;
  return m_pipeline ? m_pipeline->limiterLatencyFrames() : 0;
}

QString EngineController::listeningPresetName() const {
  return m_listeningPresetName;
}

bool EngineController::listeningCorrectionActive() const {
  if (m_outputRoutingMode.load(std::memory_order_relaxed) != 0)
    return false;
  if (m_globalDspBypass.load(std::memory_order_relaxed))
    return false;
  return !m_listeningCorrectionBypassed.load(std::memory_order_relaxed);
}

bool EngineController::isGeqBypassed() const {
  return m_geqBypassed.load(std::memory_order_relaxed);
}

void EngineController::setGeqBypassed(bool bypass) {
  setDspNodeBypass(QStringLiteral("GEQ"), bypass);
}

bool EngineController::isPeqBypassed() const {
  return m_peqBypassed.load(std::memory_order_relaxed);
}

void EngineController::setPeqBypassed(bool bypass) {
  setDspNodeBypass(QStringLiteral("PEQ"), bypass);
}

int EngineController::externalInsertState() const {
  if (!m_insertNode)
    return 0;
  return static_cast<int>(m_insertNode->bridge().state());
}

QString EngineController::externalInsertStateText() const {
  if (!m_insertNode)
    return "Not Configured";
  return QString::fromUtf8(engine::insert::ExternalInsertBridge::stateToString(
      m_insertNode->bridge().state()));
}

QString EngineController::externalInsertHealthWarning() const {
  if (!m_insertNode) {
    return QString();
  }
  const auto &bridge = m_insertNode->bridge();
  const auto st = bridge.state();

  if (st == engine::insert::InsertState::XRun) {
    const QString err = QString::fromStdString(bridge.lastError());
    return err.isEmpty() ? QStringLiteral("Transport XRUN / dropout detected")
                         : err;
  }

  if (!engine::insert::ExternalInsertBridge::isOperationalState(st)) {
    return QString();
  }

  if (!m_calLastError.isEmpty()) {
    return m_calLastError;
  }

  const auto cand = bridge.latencyCalibrationCandidate();
  if (cand.hasMeasurement &&
      (cand.confidence == engine::insert::LatencyConfidence::LowSnr ||
       cand.confidence == engine::insert::LatencyConfidence::Unstable)) {
    return QString::fromStdString(cand.summary);
  }

  if (cand.hasMeasurement &&
      cand.confidence == engine::insert::LatencyConfidence::High &&
      cand.recommendedFrames >= 0) {
    const int64_t applied =
        static_cast<int64_t>(m_insertNode->delayBuffer().delayFrames());
    if (applied > 0 && std::abs(cand.recommendedFrames - applied) > 2) {
      return QStringLiteral("Alignment drift: measured %1 fr vs applied %2 fr")
          .arg(cand.recommendedFrames)
          .arg(applied);
    }
  }

  return QString();
}

int EngineController::externalInsertStatusSeverity() const {
  if (!m_insertNode) {
    return 0;
  }
  const auto st = m_insertNode->bridge().state();
  switch (st) {
  case engine::insert::InsertState::HostNotFound:
  case engine::insert::InsertState::RateMismatch:
  case engine::insert::InsertState::BufferMismatch:
  case engine::insert::InsertState::Disconnected:
  case engine::insert::InsertState::Error:
    return 4; // Error (red)
  case engine::insert::InsertState::XRun:
  case engine::insert::InsertState::Recovering:
    return 3; // Warning (amber/yellow)
  case engine::insert::InsertState::Connected:
  case engine::insert::InsertState::Active:
    if (!externalInsertHealthWarning().isEmpty()) {
      return 3; // Warning (calibration held/timeout or alignment drift)
    }
    if (m_calActive || m_directModeEnabled.load(std::memory_order_acquire) ||
        m_globalDspBypass.load(std::memory_order_relaxed) ||
        isExternalInsertBypassed()) {
      return 2; // Calibrating or Bypassed (non-active dry)
    }
    return 1; // Live healthy (green)
  case engine::insert::InsertState::NotConfigured:
  case engine::insert::InsertState::PortsFound:
  default:
    return 0; // Inactive / neutral
  }
}

QString EngineController::externalInsertDisplayStatus() const {
  if (!m_insertNode) {
    return QStringLiteral("NOT CONFIGURED");
  }
  const auto st = m_insertNode->bridge().state();
  switch (st) {
  case engine::insert::InsertState::NotConfigured:
    return QStringLiteral("NOT CONFIGURED");
  case engine::insert::InsertState::HostNotFound:
    return QStringLiteral("HOST NOT FOUND");
  case engine::insert::InsertState::PortsFound:
    return QStringLiteral("PORTS FOUND");
  case engine::insert::InsertState::RateMismatch:
    return QStringLiteral("RATE MISMATCH");
  case engine::insert::InsertState::BufferMismatch:
    return QStringLiteral("BUFFER MISMATCH");
  case engine::insert::InsertState::XRun:
    return QStringLiteral("XRUN / DROPOUT");
  case engine::insert::InsertState::Disconnected:
    return QStringLiteral("DISCONNECTED");
  case engine::insert::InsertState::Recovering:
    return QStringLiteral("RECOVERING");
  case engine::insert::InsertState::Error:
    return QStringLiteral("ERROR");
  case engine::insert::InsertState::Connected:
  case engine::insert::InsertState::Active: {
    if (m_calActive) {
      return QStringLiteral("CALIBRATING...");
    }
    if (!externalInsertHealthWarning().isEmpty()) {
      return QStringLiteral("LATENCY WARNING");
    }
    if (m_directModeEnabled.load(std::memory_order_acquire)) {
      return QStringLiteral("BYPASSED (DIRECT)");
    }
    if (m_globalDspBypass.load(std::memory_order_relaxed)) {
      return QStringLiteral("BYPASSED (GLOBAL)");
    }
    if (isExternalInsertBypassed()) {
      return QStringLiteral("BYPASSED (DRY)");
    }
    return st == engine::insert::InsertState::Active
               ? QStringLiteral("ACTIVE")
               : QStringLiteral("CONNECTED");
  }
  }
  return QStringLiteral("UNKNOWN");
}

bool EngineController::isExternalInsertBypassed() const {
  if (!m_insertNode)
    return true;
  if (!engine::insert::ExternalInsertBridge::isOperationalState(
          m_insertNode->bridge().state())) {
    return true;
  }
  return m_insertBypassed.load(std::memory_order_relaxed);
}

int EngineController::externalInsertReportedLatency() const {
  if (!m_insertNode)
    return 0;
  return static_cast<int>(m_insertNode->bridge().reportedLatencyFrames());
}

int EngineController::externalInsertMeasuredLatency() const {
  if (!m_insertNode)
    return -1;
  return static_cast<int>(m_insertNode->bridge().measuredLatencyFrames());
}

double EngineController::externalInsertMeasuredLatencyMs() const {
  if (!m_insertNode)
    return -1.0;
  return m_insertNode->bridge().measuredLatencyMs();
}

int EngineController::insertDelayCompensation() const {
  if (!m_insertNode)
    return 0;
  return static_cast<int>(m_insertNode->delayBuffer().delayFrames());
}

int EngineController::externalInsertXRunCount() const {
  if (!m_insertNode)
    return 0;
  return static_cast<int>(m_insertNode->bridge().xrunCount());
}

QString EngineController::externalInsertLastError() const {
  if (!m_insertNode)
    return QString();
  return QString::fromStdString(m_insertNode->bridge().lastError());
}

QString EngineController::externalInsertClientName() const {
  if (!m_insertNode)
    return QStringLiteral("Carla");
  QString client =
      QString::fromStdString(m_insertNode->bridge().config().clientName);
  return client.isEmpty() ? QStringLiteral("Carla") : client;
}

double EngineController::externalInsertSendPeak() const {
  if (!m_insertNode)
    return 0.0;
  return m_insertNode->bridge().sendPeak();
}

double EngineController::externalInsertReturnPeak() const {
  if (!m_insertNode)
    return 0.0;
  return m_insertNode->bridge().returnPeak();
}

QString EngineController::externalInsertSendPortL() const {
  if (!m_insertNode)
    return QStringLiteral("carla:audio_in_1");
  QString p = QString::fromStdString(m_insertNode->bridge().config().sendPortL);
  return p.isEmpty() ? QStringLiteral("carla:audio_in_1") : p;
}

QString EngineController::externalInsertSendPortR() const {
  if (!m_insertNode)
    return QStringLiteral("carla:audio_in_2");
  QString p = QString::fromStdString(m_insertNode->bridge().config().sendPortR);
  return p.isEmpty() ? QStringLiteral("carla:audio_in_2") : p;
}

QString EngineController::externalInsertReturnPortL() const {
  if (!m_insertNode)
    return QStringLiteral("carla:audio_out_1");
  QString p =
      QString::fromStdString(m_insertNode->bridge().config().returnPortL);
  return p.isEmpty() ? QStringLiteral("carla:audio_out_1") : p;
}

QString EngineController::externalInsertReturnPortR() const {
  if (!m_insertNode)
    return QStringLiteral("carla:audio_out_2");
  QString p =
      QString::fromStdString(m_insertNode->bridge().config().returnPortR);
  return p.isEmpty() ? QStringLiteral("carla:audio_out_2") : p;
}

bool EngineController::isExternalInsertSimulationMode() const noexcept {
  if (!m_insertTransport)
    return false;
  return m_insertTransport->diagnostics().simulationMode;
}

bool EngineController::isRenderIdle() const { return m_renderEngine.isIdle(); }

bool EngineController::isRendering() const {
  return m_renderEngine.isRendering();
}

int EngineController::renderWorkerState() const {
  return static_cast<int>(m_renderEngine.workerState());
}

QString EngineController::renderWorkerStateText() const {
  switch (m_renderEngine.workerState()) {
  case engine::render::RenderWorkerState::Idle:
    return QStringLiteral("Idle");
  case engine::render::RenderWorkerState::Starting:
    return QStringLiteral("Starting");
  case engine::render::RenderWorkerState::Rendering:
    return QStringLiteral("Rendering");
  case engine::render::RenderWorkerState::Stopping:
    return QStringLiteral("Stopping");
  }
  return QStringLiteral("Idle");
}

int EngineController::renderQueuedCount() const {
  return m_renderEngine.queuedTasksCount();
}

int EngineController::renderStatus() const {
  auto info = m_renderEngine.currentTaskInfo();
  if (info.taskId.isEmpty() && m_renderEngine.isIdle()) {
    return -1; // Idle / No active or completed task
  }
  return static_cast<int>(info.status);
}

QString EngineController::renderStatusText() const {
  auto info = m_renderEngine.currentTaskInfo();
  if (info.taskId.isEmpty() && m_renderEngine.isIdle()) {
    return QStringLiteral("Idle");
  }
  switch (info.status) {
  case engine::render::RenderStatus::Queued:
    return QStringLiteral("Queued");
  case engine::render::RenderStatus::Processing:
    return QStringLiteral("Processing");
  case engine::render::RenderStatus::Completed:
    return QStringLiteral("Completed");
  case engine::render::RenderStatus::Failed:
    return QStringLiteral("Failed");
  case engine::render::RenderStatus::Cancelled:
    return QStringLiteral("Cancelled");
  }
  return QStringLiteral("Idle");
}

QString EngineController::renderTaskId() const {
  return m_renderEngine.currentTaskInfo().taskId;
}

QString EngineController::renderType() const {
  auto info = m_renderEngine.currentTaskInfo();
  if (info.taskId.isEmpty())
    return QStringLiteral("None");
  return (info.type == engine::render::RenderType::Album)
             ? QStringLiteral("Album")
             : QStringLiteral("Track");
}

double EngineController::renderProgress() const {
  return m_renderEngine.currentTaskInfo().progress;
}

QString EngineController::renderCurrentTrackName() const {
  return m_renderEngine.currentTaskInfo().currentTrackName;
}

int EngineController::renderTrackIndex() const {
  auto info = m_renderEngine.currentTaskInfo();
  return (info.totalTracks > 0) ? (info.currentTrackIndex + 1) : 0;
}

int EngineController::renderTotalTracks() const {
  return m_renderEngine.currentTaskInfo().totalTracks;
}

QString EngineController::renderLastOutputDir() const {
  return m_renderEngine.currentTaskInfo().finalOutputDir;
}

QString EngineController::renderSerial() const {
  return m_renderEngine.currentTaskInfo().serial;
}

QString EngineController::renderErrorMessage() const {
  return m_renderEngine.currentTaskInfo().errorMessage;
}

QString EngineController::renderWarningMessage() const {
  return m_renderEngine.currentTaskInfo().warningMessage;
}

QVariantList EngineController::renderTrackResults() const {
  return m_renderEngine.currentTaskInfo().trackResults;
}

QStringList EngineController::renderOutputFiles() const {
  return m_renderEngine.currentTaskInfo().renderedFiles;
}

bool EngineController::renderRollbackPerformed() const {
  return m_renderEngine.currentTaskInfo().rollbackPerformed;
}

bool EngineController::renderRollbackSucceeded() const {
  return m_renderEngine.currentTaskInfo().rollbackSucceeded;
}

double EngineController::renderMonitorVolume() const {
  return m_pipeline ? m_pipeline->renderMonitorVolume() : 1.0;
}

double EngineController::listeningVolume() const {
  return m_pipeline ? m_pipeline->listeningVolume() : 1.0;
}

bool EngineController::renderMonitorMuted() const {
  return m_pipeline ? m_pipeline->renderMonitorMuted() : false;
}

bool EngineController::listeningMuted() const {
  return m_pipeline ? m_pipeline->listeningMuted() : false;
}

void EngineController::setSwitchingMode(int mode) {
  if (m_switchingMode.exchange(mode) != mode) {
    emit switchingModeChanged(mode);
  }
}

void EngineController::setOutputRoutingMode(int path) {
  const int prev = m_outputRoutingMode.exchange(path);
  if (prev != path) {
    emit outputRoutingModeChanged(path);
    emit diagnosticsChanged();
    QJsonObject det;
    det.insert(QStringLiteral("from"), prev == 1
                                           ? QStringLiteral("RenderMonitor")
                                           : QStringLiteral("Listening"));
    det.insert(QStringLiteral("to"), path == 1 ? QStringLiteral("RenderMonitor")
                                               : QStringLiteral("Listening"));
    det.insert(QStringLiteral("trigger"), QStringLiteral("user"));
    log::LogService::instance().log(
        "Routing", "SetOutputPath", "Success",
        path == 0 ? "Switched to Listening Path"
                  : "Switched to Render Monitor Path",
        "OutputPath", path == 0 ? "Listening" : "RenderMonitor",
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)));
  }
}

void EngineController::setGlobalDspBypass(bool bypass) {
  const bool prevBypass = m_globalDspBypass.load(std::memory_order_relaxed);
  if (prevBypass == bypass &&
      !m_globalBypassDesynced.load(std::memory_order_relaxed)) {
    return;
  }

  if (!m_pipeline) {
    m_globalDspBypass.store(bypass, std::memory_order_relaxed);
    m_globalBypassDesynced.store(false, std::memory_order_relaxed);
    if (m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
      syncMasterDspToRenderEngine();
    }
    emit globalDspBypassChanged(bypass);
    return;
  }

  engine::dsp::DspCommand cmdMaster;
  cmdMaster.type = engine::dsp::DspCommandType::SetGlobalBypass;
  cmdMaster.subIndex = 0; // Master
  cmdMaster.boolFlag1 = bypass ? 1 : 0;

  engine::dsp::DspCommand cmdListen;
  cmdListen.type = engine::dsp::DspCommandType::SetGlobalBypass;
  cmdListen.subIndex = 1; // Listening
  cmdListen.boolFlag1 = bypass ? 1 : 0;

  // P1-1: Atomically enqueue both Master and Listening commands under a single
  // producer lock. pushTwo() guarantees that either BOTH commands are enqueued
  // or NEITHER is enqueued. Partial bypass state between Master and Listening
  // chains is structurally impossible.
  if (!m_pipeline->paramQueue().pushTwo(cmdMaster, cmdListen)) {
    QJsonObject det;
    det.insert(QStringLiteral("scope"), QStringLiteral("global"));
    det.insert(
        QStringLiteral("target_chains"),
        QJsonArray{QStringLiteral("Master"), QStringLiteral("Listening")});
    det.insert(QStringLiteral("bypassed"), bypass);
    det.insert(QStringLiteral("stage"), QStringLiteral("dsp_queue_push"));
    log::LogService::instance().log(
        "DSP", "GlobalBypass", "Failed",
        QString("Failed to queue Global DSP Bypass: queue full (code: 3001)"),
        "DSPQueue", "Pipeline",
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
        QString(), QString(), log::ErrorCode::DspQueueFull, 0.0);
    emit dspQueueOverflowWarning(static_cast<int>(cmdMaster.type));
    emit globalDspBypassChanged(prevBypass);
    return;
  }

  m_globalDspBypass.store(bypass, std::memory_order_relaxed);
  m_globalBypassDesynced.store(false, std::memory_order_relaxed);

  // Section 10.2.3 & 5.9: Global DSP Bypass is temporary and does NOT destroy
  // individual DSP node ON/OFF states!
  if (m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }
  emit globalDspBypassChanged(bypass);
  emit externalInsertStatusChanged();
  emit diagnosticsChanged();
  emit peqParametersChanged();
  emit geqParametersChanged();
  emit filterParametersChanged();
  emit compressorParametersChanged();
  emit limiterParametersChanged();
  emit reverbParametersChanged();
  QJsonObject bypassDet;
  bypassDet.insert(QStringLiteral("scope"), QStringLiteral("global"));
  bypassDet.insert(
      QStringLiteral("target_chains"),
      QJsonArray{QStringLiteral("Master"), QStringLiteral("Listening")});
  bypassDet.insert(QStringLiteral("bypassed"), bypass);
  bypassDet.insert(QStringLiteral("trigger"), QStringLiteral("user"));
  log::LogService::instance().log(
      "DSP", "GlobalBypass", "Success",
      bypass ? "Global DSP Bypass Engaged" : "Global DSP Bypass Disengaged",
      "DSPChain", "Master",
      QString::fromUtf8(
          QJsonDocument(bypassDet).toJson(QJsonDocument::Compact)));
}

bool EngineController::resyncGlobalDspBypass() {
  if (!m_pipeline)
    return false;
  const bool target = m_globalDspBypass.load(std::memory_order_relaxed);

  engine::dsp::DspCommand cmdMaster;
  cmdMaster.type = engine::dsp::DspCommandType::SetGlobalBypass;
  cmdMaster.subIndex = 0;
  cmdMaster.boolFlag1 = target ? 1 : 0;

  engine::dsp::DspCommand cmdListen;
  cmdListen.type = engine::dsp::DspCommandType::SetGlobalBypass;
  cmdListen.subIndex = 1;
  cmdListen.boolFlag1 = target ? 1 : 0;

  if (!m_pipeline->paramQueue().hasSpace(2)) {
    log::LogService::instance().log("DSP", "GlobalBypassResync", "Failed",
                                    "Failed to resynchronize Global DSP "
                                    "Bypass: parameter queue full (code: 3005)",
                                    "DSPQueue", "Pipeline");
    return false;
  }

  if (m_pipeline->paramQueue().pushTwo(cmdMaster, cmdListen)) {
    m_globalBypassDesynced.store(false, std::memory_order_relaxed);
    log::LogService::instance().log(
        "DSP", "GlobalBypassResync", "Success",
        "Global DSP Bypass resynchronized successfully", "DSPChain", "Master");
    emit globalDspBypassChanged(target);
    return true;
  }

  return false;
}

void EngineController::setMasterMute(bool mute) {
  if (mute && m_directModeEnabled.load(std::memory_order_relaxed)) {
    setDirectModeEnabled(false);
  }
  bool prev = m_masterMute.exchange(mute);
  if (prev != mute) {
    emit masterMuteChanged(mute);
    emit diagnosticsChanged();
    log::LogService::instance().log("MasterControl", "Mute", "Success",
                                    mute ? "Master Output Muted"
                                         : "Master Output Unmuted",
                                    "Master", mute ? "MuteOn" : "MuteOff");
  }
}

void EngineController::setMasterMuteL(bool mute) {
  if (mute && m_directModeEnabled.load(std::memory_order_relaxed)) {
    setDirectModeEnabled(false);
  }
  const bool prev = m_masterMuteL.exchange(mute, std::memory_order_relaxed);
  if (prev != mute) {
    emit masterMuteLChanged(mute);
    emit diagnosticsChanged();
    log::LogService::instance().log("MasterControl", "MuteL", "Success",
                                    mute ? "Master Left Muted"
                                         : "Master Left Unmuted",
                                    "Master", mute ? "MuteLOn" : "MuteLOff");
  }
}

void EngineController::setMasterMuteR(bool mute) {
  if (mute && m_directModeEnabled.load(std::memory_order_relaxed)) {
    setDirectModeEnabled(false);
  }
  const bool prev = m_masterMuteR.exchange(mute, std::memory_order_relaxed);
  if (prev != mute) {
    emit masterMuteRChanged(mute);
    emit diagnosticsChanged();
    log::LogService::instance().log("MasterControl", "MuteR", "Success",
                                    mute ? "Master Right Muted"
                                         : "Master Right Unmuted",
                                    "Master", mute ? "MuteROn" : "MuteROff");
  }
}

void EngineController::setMasterBalance(double balance) {
  const double clamped = std::clamp(balance, -1.0, 1.0);
  const double prev =
      m_masterBalance.exchange(clamped, std::memory_order_relaxed);
  if (std::abs(prev - clamped) > 1e-6) {
    if (SettingsManager::instance().isLoaded() && !m_applyingInitialSettings) {
      SettingsManager::instance().setMasterBalance(clamped, false);
      scheduleDeferredSettingsSave();
    }
    emit masterBalanceChanged(clamped);
    emit diagnosticsChanged();
  }
}

void EngineController::setMonitorDimEnabled(bool dim) {
  if (!m_pipeline)
    return;
  if (m_pipeline->monitorDimEnabled() != dim) {
    m_pipeline->setMonitorDimEnabled(dim);
    emit monitorDimEnabledChanged(dim);
    emit diagnosticsChanged();
    log::LogService::instance().log(
        "MasterControl", "MonitorDim", "Success",
        dim ? "Monitor Dim -20 dB engaged (Listening / Render Monitor only)"
            : "Monitor Dim disengaged",
        "Master", dim ? "DimOn" : "DimOff");
  }
}

void EngineController::setMasterGain(double gain) {
  const double clamped = std::clamp(gain, 0.0, 2.0);
  const double prev = m_masterGain.exchange(clamped);
  const double prevL =
      m_masterGainL.exchange(clamped, std::memory_order_relaxed);
  const double prevR =
      m_masterGainR.exchange(clamped, std::memory_order_relaxed);
  if (prev != clamped || prevL != clamped || prevR != clamped) {
    if (SettingsManager::instance().isLoaded() && !m_applyingInitialSettings) {
      SettingsManager::instance().setMasterGainL(clamped, false);
      SettingsManager::instance().setMasterGainR(clamped, false);
      scheduleDeferredSettingsSave();
    }
    emit masterGainChanged(clamped);
    emit masterGainLChanged(clamped);
    emit masterGainRChanged(clamped);
    emit diagnosticsChanged();
  }
}

void EngineController::setMasterGainL(double gain) {
  const double clamped = std::clamp(gain, 0.0, 2.0);
  const double prev =
      m_masterGainL.exchange(clamped, std::memory_order_relaxed);
  if (prev != clamped) {
    if (SettingsManager::instance().isLoaded() && !m_applyingInitialSettings) {
      SettingsManager::instance().setMasterGainL(clamped, false);
      scheduleDeferredSettingsSave();
    }
    emit masterGainLChanged(clamped);
    const double avg =
        (clamped + m_masterGainR.load(std::memory_order_relaxed)) * 0.5;
    m_masterGain.store(avg, std::memory_order_relaxed);
    emit masterGainChanged(avg);
    emit diagnosticsChanged();
  }
}

void EngineController::setMasterGainR(double gain) {
  const double clamped = std::clamp(gain, 0.0, 2.0);
  const double prev =
      m_masterGainR.exchange(clamped, std::memory_order_relaxed);
  if (prev != clamped) {
    if (SettingsManager::instance().isLoaded() && !m_applyingInitialSettings) {
      SettingsManager::instance().setMasterGainR(clamped, false);
      scheduleDeferredSettingsSave();
    }
    emit masterGainRChanged(clamped);
    const double avg =
        (m_masterGainL.load(std::memory_order_relaxed) + clamped) * 0.5;
    m_masterGain.store(avg, std::memory_order_relaxed);
    emit masterGainChanged(avg);
    emit diagnosticsChanged();
  }
}

void EngineController::play(const QString &deckId) {
  if (!m_deckManager || deckId.isEmpty())
    return;
  char id = deckId.toUpper().at(0).toLatin1();
  auto *d = m_deckManager->deck(id);
  if (d) {
    if (m_deckManager->activeDeckId() != id) {
      switchDeck(deckId, m_switchingMode);
    }
    // Auto-pause any other playing deck so simultaneous dual-deck playback does
    // not occur.
    for (char otherId : {'A', 'B', 'C', 'D'}) {
      if (otherId == id)
        continue;
      if (auto *other = m_deckManager->deck(otherId)) {
        if (other->isPlaying()) {
          other->pause();
          emit deckStateChanged(QString(otherId));
          const auto oInfo = other->trackInfo();
          const double oSr = oInfo.sampleRate;
          const double oPosMs =
              (oSr > 0.0)
                  ? (static_cast<double>(other->playhead()) * 1000.0 / oSr)
                  : 0.0;
          const double oDurMs =
              (oSr > 0.0)
                  ? (static_cast<double>(oInfo.totalFrames) * 1000.0 / oSr)
                  : 0.0;
          QJsonObject oDet;
          oDet.insert(QStringLiteral("deck"), QString(otherId));
          oDet.insert(QStringLiteral("trigger"), QStringLiteral("auto_pause"));
          oDet.insert(QStringLiteral("reason_deck"), deckId);
          oDet.insert(QStringLiteral("path"),
                      QString::fromStdString(oInfo.path));
          oDet.insert(QStringLiteral("position_ms"), oPosMs);
          oDet.insert(QStringLiteral("duration_ms_track"), oDurMs);
          log::LogService::instance().log(
              "Transport", "Pause", "Success",
              QString("Deck %1 auto-paused (playback started on Deck %2)")
                  .arg(QString(otherId), deckId),
              "Deck", QString(otherId),
              QString::fromUtf8(
                  QJsonDocument(oDet).toJson(QJsonDocument::Compact)));
        }
      }
    }
    followActiveDeckSampleRateIfDirectMode();
    if (m_pipeline) {
      m_pipeline->invalidateLevel1Measurement();
      m_pipeline->setTransportStopped(false);
      m_pipeline->setTransportPaused(false);
    }
    if (!d->isPlaying()) {
      m_deckManager->armTransportFadeIn();
    }
    d->play();
    emit deckStateChanged(deckId);
    const auto info = d->trackInfo();
    const double sr = info.sampleRate;
    const double posMs =
        (sr > 0.0) ? (static_cast<double>(d->playhead()) * 1000.0 / sr) : 0.0;
    const double durMs =
        (sr > 0.0) ? (static_cast<double>(info.totalFrames) * 1000.0 / sr)
                   : 0.0;
    QJsonObject det;
    det.insert(QStringLiteral("deck"), deckId);
    det.insert(QStringLiteral("trigger"), QStringLiteral("user"));
    det.insert(QStringLiteral("path"), QString::fromStdString(info.path));
    det.insert(QStringLiteral("position_ms"), posMs);
    det.insert(QStringLiteral("duration_ms_track"), durMs);
    log::LogService::instance().log(
        "Transport", "Play", "Success", "Deck " + deckId + " started playback",
        "Deck", deckId,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)));
  }
}

void EngineController::pause(const QString &deckId) {
  if (!m_deckManager || deckId.isEmpty())
    return;
  char id = deckId.toUpper().at(0).toLatin1();
  auto *d = m_deckManager->deck(id);
  if (d) {
    const uint32_t holdSeq = beginTransportFadeOutHold(id);
    d->pause();
    if (holdSeq != 0 && m_deckManager->activeHoldSeq() == holdSeq) {
      m_deckManager->releaseRateChangeHold(holdSeq);
    }
    if (m_pipeline && m_deckManager->activeDeckId() == id) {
      m_pipeline->setTransportPaused(true);
    }
    emit deckStateChanged(deckId);
    const auto info = d->trackInfo();
    const double sr = info.sampleRate;
    const double posMs =
        (sr > 0.0) ? (static_cast<double>(d->playhead()) * 1000.0 / sr) : 0.0;
    const double durMs =
        (sr > 0.0) ? (static_cast<double>(info.totalFrames) * 1000.0 / sr)
                   : 0.0;
    QJsonObject det;
    det.insert(QStringLiteral("deck"), deckId);
    det.insert(QStringLiteral("trigger"), QStringLiteral("user"));
    det.insert(QStringLiteral("path"), QString::fromStdString(info.path));
    det.insert(QStringLiteral("position_ms"), posMs);
    det.insert(QStringLiteral("duration_ms_track"), durMs);
    log::LogService::instance().log(
        "Transport", "Pause", "Success", "Deck " + deckId + " paused", "Deck",
        deckId,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)));
  }
}

void EngineController::stop(const QString &deckId) {
  if (!m_deckManager || deckId.isEmpty())
    return;
  char id = deckId.toUpper().at(0).toLatin1();
  auto *d = m_deckManager->deck(id);
  if (d) {
    const auto info = d->trackInfo();
    const double sr = info.sampleRate;
    const double posMs =
        (sr > 0.0) ? (static_cast<double>(d->playhead()) * 1000.0 / sr) : 0.0;
    const double durMs =
        (sr > 0.0) ? (static_cast<double>(info.totalFrames) * 1000.0 / sr)
                   : 0.0;
    const uint32_t holdSeq = beginTransportFadeOutHold(id);
    d->stop();
    if (holdSeq != 0 && m_deckManager->activeHoldSeq() == holdSeq) {
      m_deckManager->releaseRateChangeHold(holdSeq);
    }
    if (m_pipeline && m_deckManager->activeDeckId() == id) {
      m_pipeline->setTransportPaused(false);
      m_pipeline->setTransportStopped(true);
      m_pipeline->resetTruePeakHold();
      emit dspTelemetryChanged();
    }
    emit deckStateChanged(deckId);
    QJsonObject det;
    det.insert(QStringLiteral("deck"), deckId);
    det.insert(QStringLiteral("trigger"), QStringLiteral("user"));
    det.insert(QStringLiteral("path"), QString::fromStdString(info.path));
    det.insert(QStringLiteral("position_ms"), posMs);
    det.insert(QStringLiteral("duration_ms_track"), durMs);
    log::LogService::instance().log(
        "Transport", "Stop", "Success", "Deck " + deckId + " stopped", "Deck",
        deckId,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)));
  }
}

void EngineController::recordSeekEvent(char deckChar, int64_t beforeFrame,
                                       const engine::decoder::SeekResult &res,
                                       const QString &trigger,
                                       double durationMs,
                                       const std::string &trackPath) {
  const QString deckStr(deckChar);
  const double sr = res.sampleRateHz;
  auto framesToMs = [sr](int64_t frames) -> double {
    return (sr > 0.0) ? (static_cast<double>(frames) * 1000.0 / sr) : 0.0;
  };

  const double posBeforeMs = framesToMs(beforeFrame);
  const double requestedMs = framesToMs(res.requestedFrame);
  const double actualMs = framesToMs(res.actualFrame);

  QJsonObject details;
  details.insert(QStringLiteral("deck"), deckStr);
  details.insert(QStringLiteral("trigger"), trigger);
  details.insert(QStringLiteral("path"), QString::fromStdString(trackPath));
  details.insert(QStringLiteral("sample_rate_hz"), sr);
  details.insert(QStringLiteral("position_ms_before"), posBeforeMs);
  details.insert(QStringLiteral("requested_position_ms"), requestedMs);
  details.insert(QStringLiteral("position_ms_after"), actualMs);
  details.insert(QStringLiteral("actual_position_ms"), actualMs);
  details.insert(QStringLiteral("requested_frame"),
                 static_cast<qint64>(res.requestedFrame));
  details.insert(QStringLiteral("actual_frame"),
                 static_cast<qint64>(res.actualFrame));
  details.insert(QStringLiteral("within_buffer"), res.withinBuffer);

  if (!res.success) {
    details.insert(QStringLiteral("stage"), QString::fromStdString(res.stage));
    if (!res.errorMessage.empty()) {
      details.insert(QStringLiteral("error_detail"),
                     QString::fromStdString(res.errorMessage));
    }
  }

  const QString detailsJson =
      QString::fromUtf8(QJsonDocument(details).toJson(QJsonDocument::Compact));
  const QString status =
      res.success ? QStringLiteral("Success") : QStringLiteral("Failed");
  const QString msg =
      res.success
          ? QString("Deck %1 seek to %2 ms (trigger: %3, within_buffer: %4)")
                .arg(deckStr)
                .arg(actualMs, 0, 'f', 1)
                .arg(trigger)
                .arg(res.withinBuffer ? "true" : "false")
          : QString("Deck %1 seek failed at stage '%2' (trigger: %3)")
                .arg(deckStr)
                .arg(QString::fromStdString(res.stage))
                .arg(trigger);

  log::LogService::instance().log(
      QStringLiteral("Transport"), QStringLiteral("Seek"), status, msg,
      QStringLiteral("Deck"), deckStr, detailsJson, QString(), QString(),
      res.success ? 0 : res.errorCode, durationMs);
}

void EngineController::seek(const QString &deckId, qint64 targetFrame) {
  seekWithTrigger(deckId, targetFrame, QStringLiteral("user"));
}

void EngineController::seekWithTrigger(const QString &deckId,
                                       qint64 targetFrame,
                                       const QString &trigger) {
  if (!m_deckManager || deckId.isEmpty())
    return;
  char id = deckId.toUpper().at(0).toLatin1();
  auto *d = m_deckManager->deck(id);
  if (d) {
    const int64_t beforeFrame = d->playhead();
    const std::string trackPath = d->trackInfo().path;
    const auto start = std::chrono::steady_clock::now();
    const uint32_t holdSeq = d->isPlaying() ? beginTransportFadeOutHold(id) : 0;
    const auto res = d->seekWithResult(targetFrame);
    if (holdSeq != 0 && m_deckManager->activeHoldSeq() == holdSeq) {
      m_deckManager->releaseRateChangeHold(holdSeq);
    }
    const double durationMs = std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - start)
                                  .count();

    recordSeekEvent(id, beforeFrame, res, trigger, durationMs, trackPath);
    emit deckStateChanged(deckId);
  }
}

void EngineController::switchDeck(const QString &targetDeckId, int mode) {
  if (!m_deckManager || targetDeckId.isEmpty())
    return;
  char id = targetDeckId.toUpper().at(0).toLatin1();
  auto smode = (mode == 1) ? engine::deck::SwitchingMode::Comparative
                           : engine::deck::SwitchingMode::Normal;
  const bool holdForRateChange = shouldHoldForDirectRateChange(id);
  auto res = m_deckManager->switchDeck(id, smode, holdForRateChange);
  if (res.success) {
    followActiveDeckSampleRateIfDirectMode();
    updateSourceBitDepthFromActiveDeck();
    if (m_pipeline) {
      m_pipeline->invalidateLevel1Measurement();
      const auto *actDeck = m_deckManager->activeDeck();
      const bool actStopped =
          (!actDeck ||
           actDeck->state() == engine::deck::TransportState::Stopped);
      m_pipeline->setTransportStopped(actStopped);
      if (actStopped) {
        m_pipeline->resetTruePeakHold();
      }
    }
    emit activeDeckChanged(targetDeckId);
    emit deckStateChanged("A");
    emit deckStateChanged("B");
    emit deckStateChanged("C");
    emit deckStateChanged("D");
    emit diagnosticsChanged();
    const QString modeStr = (mode == 1) ? QStringLiteral("Comparative")
                                        : QStringLiteral("Normal");
    QJsonObject det;
    det.insert(QStringLiteral("source_deck"), QString(res.sourceDeck));
    det.insert(QStringLiteral("target_deck"), QString(res.targetDeck));
    det.insert(QStringLiteral("mode"), modeStr);
    det.insert(QStringLiteral("graph_rate_hz"), m_deckManager->graphRate());
    det.insert(QStringLiteral("ramp_frames"),
               static_cast<qint64>(res.rampFrames));
    det.insert(QStringLiteral("fade_out_frames"),
               static_cast<qint64>(res.plannedFadeOutFrames));
    det.insert(QStringLiteral("zero_frames"),
               static_cast<qint64>(res.plannedZeroFrames));
    det.insert(QStringLiteral("fade_in_frames"),
               static_cast<qint64>(res.plannedFadeInFrames));
    det.insert(QStringLiteral("audio_transition_ms"), res.muteTimeMs);
    det.insert(QStringLiteral("call_duration_ms"), res.callDurationMs);
    if (res.hasLastMeasuredTransition) {
      det.insert(QStringLiteral("prev_measured_fade_out_frames"),
                 static_cast<qint64>(res.lastMeasuredFadeOutFrames));
      det.insert(QStringLiteral("prev_measured_zero_frames"),
                 static_cast<qint64>(res.lastMeasuredZeroFrames));
      det.insert(QStringLiteral("prev_measured_fade_in_frames"),
                 static_cast<qint64>(res.lastMeasuredFadeInFrames));
      det.insert(QStringLiteral("prev_measured_transition_ms"),
                 res.lastMeasuredTransitionMs);
    }
    log::LogService::instance().log(
        "Deck", "SwitchDeck", "Success",
        QString("Switched active deck to %1 (%2 mode, audio transition: %3 ms)")
            .arg(targetDeckId)
            .arg(modeStr)
            .arg(res.muteTimeMs, 0, 'f', 2),
        "Deck", targetDeckId,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
        QString(), QString(), 0, res.callDurationMs);
    if (res.hadSeek) {
      const auto *tgtDeck = m_deckManager->deck(res.targetDeck);
      const std::string tgtPath =
          tgtDeck ? tgtDeck->trackInfo().path : std::string();
      recordSeekEvent(res.targetDeck, res.seekBeforeFrame, res.seekResult,
                      QStringLiteral("compare_switch"), res.seekDurationMs,
                      tgtPath);
    }
  }
}

void EngineController::quickSwitchAB() {
  if (!m_deckManager)
    return;
  auto smode = (m_switchingMode == 1) ? engine::deck::SwitchingMode::Comparative
                                      : engine::deck::SwitchingMode::Normal;
  const char curActive = m_deckManager->activeDeckId();
  const char targetChar = (curActive == 'A') ? 'B' : 'A';
  const bool holdForRateChange = shouldHoldForDirectRateChange(targetChar);
  auto res = m_deckManager->quickSwitchAB(smode, holdForRateChange);
  if (res.success) {
    followActiveDeckSampleRateIfDirectMode();
    updateSourceBitDepthFromActiveDeck();
    if (m_pipeline) {
      m_pipeline->invalidateLevel1Measurement();
      const auto *actDeck = m_deckManager->activeDeck();
      const bool actStopped =
          (!actDeck ||
           actDeck->state() == engine::deck::TransportState::Stopped);
      m_pipeline->setTransportStopped(actStopped);
      if (actStopped) {
        m_pipeline->resetTruePeakHold();
      }
    }
    QString act(res.targetDeck);
    emit activeDeckChanged(act);
    emit deckStateChanged("A");
    emit deckStateChanged("B");
    emit deckStateChanged("C");
    emit deckStateChanged("D");
    emit diagnosticsChanged();
    if (res.hadSeek) {
      const auto *tgtDeck = m_deckManager->deck(res.targetDeck);
      const std::string tgtPath =
          tgtDeck ? tgtDeck->trackInfo().path : std::string();
      recordSeekEvent(res.targetDeck, res.seekBeforeFrame, res.seekResult,
                      QStringLiteral("compare_switch"), res.seekDurationMs,
                      tgtPath);
    }
  }
}

void EngineController::setDeckLocked(const QString &deckId, bool locked) {
  if (!m_deckManager || deckId.isEmpty())
    return;
  char id = deckId.toUpper().at(0).toLatin1();
  auto *d = m_deckManager->deck(id);
  if (d) {
    d->setLocked(locked);
    emit deckStateChanged(deckId);
    log::LogService::instance().log("Deck", "DeckLock", "Success",
                                    QString("Deck %1 lock %2")
                                        .arg(deckId)
                                        .arg(locked ? "Engaged" : "Disengaged"),
                                    "Deck", deckId);
  }
}

QString EngineController::lastTrackLoadError() const {
  std::lock_guard<std::mutex> lock(m_trackLoadErrorMutex);
  return m_lastTrackLoadError;
}

int EngineController::lastTrackLoadErrorCode() const noexcept {
  return static_cast<int>(
      m_lastTrackLoadErrorCode.load(std::memory_order_acquire));
}

void EngineController::recordTrackLoadFailure(const QString &deckId,
                                              const QString &path,
                                              int32_t errorCode,
                                              const QString &message) {
  {
    std::lock_guard<std::mutex> lock(m_trackLoadErrorMutex);
    m_lastTrackLoadError = message;
  }
  m_lastTrackLoadErrorCode.store(errorCode, std::memory_order_release);
  emit deckLoadFailed(deckId, path, static_cast<int>(errorCode), message);
}

void EngineController::clearTrackLoadFailure() {
  {
    std::lock_guard<std::mutex> lock(m_trackLoadErrorMutex);
    m_lastTrackLoadError.clear();
  }
  m_lastTrackLoadErrorCode.store(0, std::memory_order_release);
}

bool EngineController::rejectOperationIfDeckLocked(const QString &deckId,
                                                   const QString &operation,
                                                   const QString &targetPath) {
  if (!m_deckManager || deckId.trimmed().isEmpty())
    return false;
  const QString normDeckId = deckId.trimmed().toUpper().left(1);
  char id = normDeckId.at(0).toLatin1();
  auto *d = m_deckManager->deck(id);
  if (!d || !d->isLocked())
    return false;

  const bool isFolderOp =
      (operation == QStringLiteral("StartFolderSession") ||
       operation == QStringLiteral("StartFolderSessionFromDeck") ||
       operation == QStringLiteral("StartSession") ||
       operation == QStringLiteral("StartFromDeck"));
  const bool isFromDeck =
      (operation == QStringLiteral("StartFolderSessionFromDeck") ||
       operation == QStringLiteral("StartFromDeck"));
  const QString opName =
      isFolderOp
          ? (isFromDeck ? QStringLiteral("StartFromDeck")
                        : QStringLiteral("StartSession"))
          : QStringLiteral("LoadTrack");
  const QString attemptedOp =
      isFolderOp
          ? (isFromDeck ? QStringLiteral("StartFolderSessionFromDeck")
                        : QStringLiteral("StartFolderSession"))
          : QStringLiteral("LoadTrack");
  const QString category =
      isFolderOp ? QStringLiteral("FolderSession") : QStringLiteral("Deck");
  const QString targetType =
      targetPath.isEmpty()
          ? QStringLiteral("Deck")
          : (isFolderOp ? QStringLiteral("Folder") : QStringLiteral("File"));
  const QString target = targetPath.isEmpty() ? normDeckId : targetPath;

  QJsonObject det;
  det.insert(QStringLiteral("deck"), normDeckId);
  det.insert(QStringLiteral("attempted_operation"), attemptedOp);
  det.insert(QStringLiteral("trigger"), QStringLiteral("user"));
  det.insert(QStringLiteral("stage"), QStringLiteral("deck_lock_check"));
  det.insert(QStringLiteral("reason"), QStringLiteral("deck_locked"));
  det.insert(QStringLiteral("deck_locked"), true);
  if (!targetPath.isEmpty()) {
    det.insert(isFolderOp ? QStringLiteral("folder_path")
                          : QStringLiteral("path"),
               targetPath);
  }

  const QString logMsg =
      isFolderOp
          ? (targetPath.isEmpty()
                 ? QString("Rejected folder session start on locked Deck %1")
                       .arg(normDeckId)
                 : QString("Rejected folder session start on locked Deck %1: %2")
                       .arg(normDeckId, targetPath))
          : (targetPath.isEmpty()
                 ? QString("Rejected track load on locked Deck %1")
                       .arg(normDeckId)
                 : QString("Rejected track load on locked Deck %1: %2")
                       .arg(normDeckId, QFileInfo(targetPath).fileName()));

  const QString uiMsg =
      isFolderOp
          ? tr("Deck %1 is locked. Unlock it to start a folder session.")
                .arg(normDeckId)
          : tr("Deck %1 is locked. Unlock it to load a track.")
                .arg(normDeckId);

  log::LogService::instance().log(
      category, opName, QStringLiteral("Failed"), logMsg, targetType, target,
      QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
      QString(), QString(), log::ErrorCode::DeckLockedOperationRejected, 0.0);
  recordTrackLoadFailure(normDeckId, targetPath,
                         log::ErrorCode::DeckLockedOperationRejected, uiMsg);
  return true;
}

bool EngineController::loadWorkspaceTrack(const QString &deckId,
                                          const QString &relativePath) {
  auto &wsMgr = engine::workspace::WorkspaceManager::instance();
  if (!wsMgr.hasOpenWorkspace()) {
    const QString msg = tr("Cannot load workspace track into Deck %1: no "
                           "workspace is open (Error %2).")
                            .arg(deckId)
                            .arg(log::ErrorCode::WorkspaceNotOpenFailClosed);
    recordTrackLoadFailure(deckId, relativePath,
                           log::ErrorCode::WorkspaceNotOpenFailClosed, msg);
    return false;
  }
  if (relativePath.trimmed().isEmpty()) {
    return false;
  }
  const QString candidate =
      QDir(wsMgr.openWorkspacePath()).filePath(relativePath);
  if (rejectOperationIfDeckLocked(deckId, QStringLiteral("LoadTrack"),
                                  candidate)) {
    return false;
  }
  QString wsErr;
  if (!wsMgr.isPathInsideOpenWorkspace(candidate, false, &wsErr)) {
    QString symPath;
    QString symTarget;
    const bool isSym =
        detectSymlinkOnLoadPath(candidate, &symPath, &symTarget) ||
        wsErr.contains(QStringLiteral("Symbolic link"), Qt::CaseInsensitive);
    const int32_t errCode = isSym
                                ? log::ErrorCode::TrackSymlinkRejected
                                : log::ErrorCode::WorkspaceContainmentViolation;
    const QString stage = isSym ? QStringLiteral("symlink_check")
                                : QStringLiteral("workspace_containment_check");
    const QString reason = isSym ? QStringLiteral("symlink_rejected")
                                 : QStringLiteral("containment_violation");
    QJsonObject det;
    det.insert(QStringLiteral("deck"), deckId);
    det.insert(QStringLiteral("trigger"), QStringLiteral("user"));
    det.insert(QStringLiteral("path"), candidate);
    det.insert(QStringLiteral("relative_path"), relativePath);
    det.insert(QStringLiteral("stage"), stage);
    det.insert(QStringLiteral("reason"), reason);
    det.insert(QStringLiteral("is_symlink"), isSym);
    if (!symPath.isEmpty()) {
      det.insert(QStringLiteral("symlink_path"), symPath);
    }
    if (!symTarget.isEmpty()) {
      det.insert(QStringLiteral("symlink_target"), symTarget);
    }
    det.insert(QStringLiteral("file_exists"), QFileInfo::exists(candidate));
    det.insert(QStringLiteral("retried"), false);
    if (!wsErr.isEmpty()) {
      det.insert(QStringLiteral("workspace_error"), wsErr);
    }
    const QString logMsg =
        isSym
            ? QString("Rejected symbolic link for Deck %1: %2 (symbolic links "
                      "cannot be loaded)")
                  .arg(deckId, QFileInfo(candidate).fileName())
            : (wsErr.isEmpty()
                   ? QString("Rejected workspace track for Deck %1: %2")
                         .arg(deckId, relativePath)
                   : wsErr);
    log::LogService::instance().log(
        "Deck", "LoadTrack", "Failed", logMsg, "File", candidate,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
        QString(), QString(), errCode, 0.0);
    const QString uiMsg =
        isSym ? tr("Cannot load '%1' into Deck %2: symbolic links are not "
                   "allowed (Error %3).")
                    .arg(QFileInfo(candidate).fileName(), deckId)
                    .arg(errCode)
              : (wsErr.isEmpty() ? tr("Cannot load '%1' into Deck %2: path is "
                                      "outside the open workspace (Error %3).")
                                       .arg(relativePath, deckId)
                                       .arg(errCode)
                                 : wsErr);
    recordTrackLoadFailure(deckId, candidate, errCode, uiMsg);
    return false;
  }
  return loadTrack(deckId, candidate);
}

bool EngineController::copyDeckTrackToWorkspace(const QString &deckId) {
  if (!m_deckManager || deckId.isEmpty())
    return false;
  auto &wsMgr = engine::workspace::WorkspaceManager::instance();
  if (!wsMgr.hasOpenWorkspace()) {
    emit deckWorkspaceImportFinished(
        deckId, false, QStringLiteral("Failed"),
        QStringLiteral("No workspace is open (Read-Only mode)."));
    return false;
  }

  char id = deckId.toUpper().at(0).toLatin1();
  auto *d = m_deckManager->deck(id);
  if (!d || d->trackInfo().path.empty()) {
    emit deckWorkspaceImportFinished(
        deckId, false, QStringLiteral("Failed"),
        QString("Deck %1 has no track loaded.").arg(deckId));
    return false;
  }

  const QString srcPath = QString::fromStdString(d->trackInfo().path);
  if (wsMgr.isPathInsideOpenWorkspace(srcPath, false)) {
    const QString msg = QString("Skipped self-copy: Deck %1 track is already "
                                "inside the open workspace (%2)")
                            .arg(deckId, srcPath);
    log::LogService::instance().log("Workspace", "CopyDeckTrack", "Info", msg,
                                    "Deck", deckId);
    emit deckWorkspaceImportFinished(deckId, false, QStringLiteral("SelfCopy"),
                                     msg);
    return false;
  }
  const auto res = wsMgr.importFile(srcPath);
  using engine::workspace::ImportResultStatus;
  const bool ok = res.status == ImportResultStatus::Imported ||
                  res.status == ImportResultStatus::SkippedIdentical;
  const QString statusText =
      (res.status == ImportResultStatus::Imported)
          ? QStringLiteral("Imported")
          : ((res.status == ImportResultStatus::SkippedIdentical)
                 ? QStringLiteral("Skipped")
                 : ((res.status == ImportResultStatus::Conflict)
                        ? QStringLiteral("Conflict")
                        : QStringLiteral("Failed")));
  emit deckWorkspaceImportFinished(deckId, ok, statusText, res.message);
  return ok;
}

void EngineController::setDeckOffsetFrames(const QString &deckId,
                                           qint64 offsetFrames) {
  if (!m_deckManager || deckId.isEmpty())
    return;
  char id = deckId.toUpper().at(0).toLatin1();
  auto *d = m_deckManager->deck(id);
  if (d) {
    d->setOffsetFrames(static_cast<int64_t>(offsetFrames));
    emit deckStateChanged(deckId);
    emit diagnosticsChanged();
  }
}

qint64 EngineController::getDeckOffsetFrames(const QString &deckId) const {
  if (!m_deckManager || deckId.isEmpty())
    return 0;
  char id = deckId.toUpper().at(0).toLatin1();
  const auto *d = m_deckManager->deck(id);
  return d ? static_cast<qint64>(d->offsetFrames()) : 0;
}

void EngineController::setDeckLevelMatchDb(const QString &deckId,
                                           double gainDb) {
  if (!m_deckManager || deckId.isEmpty())
    return;
  char id = deckId.toUpper().at(0).toLatin1();
  auto *d = m_deckManager->deck(id);
  if (d) {
    const double clampedDb = std::clamp(gainDb, -24.0, 24.0);
    d->setLevelMatchGainDb(clampedDb);
    if (SettingsManager::instance().isLoaded() && !m_applyingInitialSettings) {
      SettingsManager::instance().setDeckTrimDb(id, clampedDb, false);
      scheduleDeferredSettingsSave();
    }
    emit deckStateChanged(deckId);
    emit diagnosticsChanged();
  }
}

double EngineController::getDeckLevelMatchDb(const QString &deckId) const {
  if (!m_deckManager || deckId.isEmpty())
    return 0.0;
  char id = deckId.toUpper().at(0).toLatin1();
  const auto *d = m_deckManager->deck(id);
  return d ? d->levelMatchGainDb() : 0.0;
}

double EngineController::getTrackMeasuredRmsDb(const QString &deckId) const {
  if (!m_deckManager || deckId.isEmpty())
    return -96.0;
  char id = deckId.toUpper().at(0).toLatin1();
  const auto *d = m_deckManager->deck(id);
  if (!d || !d->isOpen() || d->trackInfo().path.empty())
    return -96.0;
  double rmsDb = -96.0;
  engine::deck::ReferenceDeck::measureTrackRmsDb(d->trackInfo().path, 0.0, 10.0,
                                                 rmsDb);
  return rmsDb;
}

double EngineController::getTrackMeasuredLufs(const QString &deckId) const {
  if (!m_deckManager || deckId.isEmpty())
    return -70.0;
  char id = deckId.toUpper().at(0).toLatin1();
  const auto *d = m_deckManager->deck(id);
  if (!d || !d->isOpen() || d->trackInfo().path.empty())
    return -70.0;
  double lufs = -70.0;
  engine::deck::ReferenceDeck::measureTrackLufs(d->trackInfo().path, lufs);
  return lufs;
}

namespace {
void logAutoLevelMatchLufs(const QString &refId, const QString &tgtId,
                           double deltaDb, double refLufs, double tgtLufs,
                           double durationMs = 0.0) {
  QJsonObject det;
  det.insert(QStringLiteral("method"), QStringLiteral("ITU-R BS.1770-4"));
  det.insert(QStringLiteral("ref_deck"), refId);
  det.insert(QStringLiteral("target_deck"), tgtId);
  det.insert(QStringLiteral("ref_lufs"), refLufs);
  det.insert(QStringLiteral("target_lufs"), tgtLufs);
  det.insert(QStringLiteral("delta_db"), deltaDb);

  desk32::core::log::LogService::instance().log(
      QStringLiteral("Deck"), QStringLiteral("AutoLevelMatch"),
      QStringLiteral("Success"),
      QString("Measured level match %1 -> %2: %3 dB (Ref: %4 LUFS, Target: %5 "
              "LUFS)")
          .arg(refId, tgtId)
          .arg(deltaDb, 0, 'f', 2)
          .arg(refLufs, 0, 'f', 2)
          .arg(tgtLufs, 0, 'f', 2),
      QStringLiteral("Deck"), tgtId,
      QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
      QString(), QString(), 0, durationMs);
}
} // namespace

double
EngineController::measureAndApplyDeckLevelMatch(const QString &referenceDeckId,
                                                const QString &targetDeckId) {
  if (!m_deckManager || referenceDeckId.isEmpty() || targetDeckId.isEmpty())
    return 0.0;
  auto *refDeck =
      m_deckManager->deck(referenceDeckId.toUpper().at(0).toLatin1());
  auto *tgtDeck = m_deckManager->deck(targetDeckId.toUpper().at(0).toLatin1());
  if (!refDeck || !tgtDeck || !refDeck->isOpen() || !tgtDeck->isOpen())
    return 0.0;

  const auto t0 = std::chrono::steady_clock::now();
  double refLufs = -70.0;
  double tgtLufs = -70.0;
  if (!engine::deck::ReferenceDeck::measureTrackLufs(refDeck->trackInfo().path,
                                                     refLufs) ||
      !engine::deck::ReferenceDeck::measureTrackLufs(tgtDeck->trackInfo().path,
                                                     tgtLufs))
    return 0.0;
  const double durationMs = std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - t0)
                                .count();

  const double deltaDb = std::clamp(refLufs - tgtLufs, -24.0, 24.0);
  setDeckLevelMatchDb(targetDeckId, deltaDb);
  logAutoLevelMatchLufs(referenceDeckId, targetDeckId, deltaDb, refLufs,
                        tgtLufs, durationMs);
  return deltaDb;
}

void EngineController::startAutoLevelMatch(const QString &referenceDeckId,
                                           const QStringList &targetDeckIds) {
  if (m_levelMatchInProgress.load(std::memory_order_acquire)) {
    return;
  }
  if (m_levelMatchThread.joinable()) {
    m_levelMatchThread.join();
  }
  if (!m_deckManager || referenceDeckId.isEmpty()) {
    emit levelMatchCompleted(false,
                             QStringLiteral("Reference deck is not available"));
    return;
  }

  const QString refIdNorm = referenceDeckId.toUpper().left(1);
  auto *refDeck = m_deckManager->deck(refIdNorm.at(0).toLatin1());
  if (!refDeck || !refDeck->isOpen() || refDeck->trackInfo().path.empty()) {
    emit levelMatchCompleted(
        false, QStringLiteral("Reference deck has no loaded track"));
    return;
  }
  const std::string refPath = refDeck->trackInfo().path;

  struct TargetSpec {
    QString id;
    std::string path;
  };
  std::vector<TargetSpec> targets;
  targets.reserve(static_cast<size_t>(targetDeckIds.size()));
  for (const QString &rawId : targetDeckIds) {
    if (rawId.isEmpty())
      continue;
    const QString normId = rawId.toUpper().left(1);
    if (normId == refIdNorm)
      continue;
    auto *td = m_deckManager->deck(normId.at(0).toLatin1());
    if (!td || !td->isOpen() || td->trackInfo().path.empty())
      continue;
    targets.push_back(TargetSpec{normId, td->trackInfo().path});
  }

  if (targets.empty()) {
    emit levelMatchCompleted(false,
                             QStringLiteral("No loaded target decks to match"));
    return;
  }

  m_levelMatchCancel.store(false, std::memory_order_release);
  m_levelMatchInProgress.store(true, std::memory_order_release);
  emit levelMatchStateChanged();

  m_levelMatchThread =
      std::thread([this, refIdNorm, refPath, targets = std::move(targets)]() {
        struct TargetResult {
          QString id;
          std::string path;
          double lufs{-70.0};
          bool ok{false};
        };

        const auto tStart = std::chrono::steady_clock::now();
        double refLufs = -70.0;
        const bool refOk = engine::deck::ReferenceDeck::measureTrackLufs(
            refPath, refLufs, &m_levelMatchCancel);

        std::vector<TargetResult> results;
        if (refOk && !m_levelMatchCancel.load(std::memory_order_acquire)) {
          results.reserve(targets.size());
          for (const auto &tgt : targets) {
            if (m_levelMatchCancel.load(std::memory_order_acquire))
              break;
            double tgtLufs = -70.0;
            const bool ok = engine::deck::ReferenceDeck::measureTrackLufs(
                tgt.path, tgtLufs, &m_levelMatchCancel);
            results.push_back(TargetResult{tgt.id, tgt.path, tgtLufs, ok});
          }
        }
        const double totalDurationMs =
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - tStart)
                .count();

        QMetaObject::invokeMethod(
            this,
            [this, refIdNorm, refPath, refOk, refLufs, totalDurationMs,
             results = std::move(results)]() {
              const bool cancelled =
                  m_levelMatchCancel.load(std::memory_order_acquire);
              int appliedCount = 0;

              if (!cancelled && refOk && m_deckManager) {
                const auto *refDeckNow =
                    m_deckManager->deck(refIdNorm.at(0).toLatin1());
                if (refDeckNow && refDeckNow->isOpen() &&
                    refDeckNow->trackInfo().path == refPath) {
                  for (const auto &r : results) {
                    if (!r.ok)
                      continue;
                    const auto *tgtDeckNow =
                        m_deckManager->deck(r.id.at(0).toLatin1());
                    if (!tgtDeckNow || !tgtDeckNow->isOpen() ||
                        tgtDeckNow->trackInfo().path != r.path) {
                      continue;
                    }
                    const double deltaDb =
                        std::clamp(refLufs - r.lufs, -24.0, 24.0);
                    setDeckLevelMatchDb(r.id, deltaDb);
                    logAutoLevelMatchLufs(refIdNorm, r.id, deltaDb, refLufs,
                                          r.lufs, totalDurationMs);
                    ++appliedCount;
                  }
                }
              } else if (!cancelled && !refOk) {
                log::LogService::instance().log(
                    QStringLiteral("Deck"), QStringLiteral("AutoLevelMatch"),
                    QStringLiteral("Error"),
                    QString("Auto level match failed for reference Deck %1")
                        .arg(refIdNorm),
                    QStringLiteral("Deck"), refIdNorm);
              }

              m_levelMatchInProgress.store(false, std::memory_order_release);
              emit levelMatchStateChanged();
              if (!cancelled) {
                const QString summary =
                    appliedCount > 0
                        ? QString("Matched %1 deck(s) to Deck %2 (%3 LUFS)")
                              .arg(appliedCount)
                              .arg(refIdNorm)
                              .arg(refLufs, 0, 'f', 2)
                        : QStringLiteral(
                              "Auto level match failed or returned silence");
                emit levelMatchCompleted(appliedCount > 0, summary);
              }
            },
            Qt::QueuedConnection);
      });
}

bool EngineController::loadTrack(const QString &deckId,
                                 const QString &filePath) {
  if (!m_deckManager || deckId.isEmpty())
    return false;
  char id = deckId.toUpper().at(0).toLatin1();
  auto *d = m_deckManager->deck(id);
  if (!d)
    return false;

  if (rejectOperationIfDeckLocked(deckId, QStringLiteral("LoadTrack"),
                                  filePath)) {
    return false;
  }

  QString blockReason;
  if (engine::workspace::WorkspaceManager::instance()
          .isPathBlockedByLockedWorkspace(filePath, &blockReason)) {
    QJsonObject det;
    det.insert(QStringLiteral("deck"), deckId);
    det.insert(QStringLiteral("trigger"), QStringLiteral("user"));
    det.insert(QStringLiteral("path"), filePath);
    det.insert(QStringLiteral("stage"), QStringLiteral("workspace_lock_check"));
    det.insert(QStringLiteral("reason"), QStringLiteral("workspace_locked"));
    det.insert(QStringLiteral("file_exists"), QFileInfo::exists(filePath));
    log::LogService::instance().log(
        "Deck", "LoadTrack", "Failed",
        QString("Blocked access to locked workspace file: %1").arg(filePath),
        "File", filePath,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
        QString(), QString(), log::ErrorCode::WorkspaceLockedAccessDenied, 0.0);
    const QString uiMsg =
        blockReason.isEmpty()
            ? tr("Cannot load '%1' into Deck %2: file belongs to a locked "
                 "workspace (Error %3).")
                  .arg(QFileInfo(filePath).fileName(), deckId)
                  .arg(log::ErrorCode::WorkspaceLockedAccessDenied)
            : blockReason;
    recordTrackLoadFailure(deckId, filePath,
                           log::ErrorCode::WorkspaceLockedAccessDenied, uiMsg);
    return false;
  }

  QString symPath;
  QString symTarget;
  if (detectSymlinkOnLoadPath(filePath, &symPath, &symTarget)) {
    const bool locked = d->isLocked();
    QJsonObject det;
    det.insert(QStringLiteral("deck"), deckId);
    det.insert(QStringLiteral("trigger"), QStringLiteral("user"));
    det.insert(QStringLiteral("path"), filePath);
    det.insert(QStringLiteral("stage"), QStringLiteral("symlink_check"));
    det.insert(QStringLiteral("reason"), QStringLiteral("symlink_rejected"));
    det.insert(QStringLiteral("is_symlink"), true);
    if (!symPath.isEmpty()) {
      det.insert(QStringLiteral("symlink_path"), symPath);
    }
    if (!symTarget.isEmpty()) {
      det.insert(QStringLiteral("symlink_target"), symTarget);
    }
    det.insert(QStringLiteral("deck_locked"), locked);
    det.insert(QStringLiteral("file_exists"), QFileInfo::exists(filePath));
    det.insert(QStringLiteral("retried"), false);
    log::LogService::instance().log(
        "Deck", "LoadTrack", "Failed",
        QString("Rejected symbolic link for Deck %1: %2 (symbolic links cannot "
                "be loaded)")
            .arg(deckId, QFileInfo(filePath).fileName()),
        "File", filePath,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
        QString(), QString(), log::ErrorCode::TrackSymlinkRejected, 0.0);
    const QString uiMsg = tr("Cannot load '%1' into Deck %2: symbolic links "
                             "are not allowed (Error %3).")
                              .arg(QFileInfo(filePath).fileName(), deckId)
                              .arg(log::ErrorCode::TrackSymlinkRejected);
    recordTrackLoadFailure(deckId, filePath,
                           log::ErrorCode::TrackSymlinkRejected, uiMsg);
    return false;
  }

  const auto start = std::chrono::steady_clock::now();
  const uint32_t holdSeq = beginTransportFadeOutHold(id);
  bool ok = d->loadTrack(filePath.toStdString(), m_deckManager->graphRate());
  const double loadMs = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - start)
                            .count();

  if (ok) {
    clearTrackLoadFailure();
    if (m_waveformExtractor && !d->trackInfo().path.empty()) {
      m_waveformExtractor->requestWaveform(d->trackInfo().path);
    }
    if (const auto *ra = d->folderSession().readAheadTrack()) {
      if (m_waveformExtractor && !ra->path.empty()) {
        m_waveformExtractor->requestWaveform(ra->path);
      }
    }
    if (m_deckManager->activeDeckId() == id) {
      followActiveDeckSampleRateIfDirectMode();
      updateSourceBitDepthFromActiveDeck();
      if (m_pipeline) {
        m_pipeline->invalidateLevel1Measurement();
        m_pipeline->setTransportStopped(true);
        m_pipeline->resetTruePeakHold();
      }
    }
    emit deckStateChanged(deckId);
    emit diagnosticsChanged();
    const auto info = d->trackInfo();
    const double sr = info.sampleRate;
    const double durMs =
        (sr > 0.0) ? (static_cast<double>(info.totalFrames) * 1000.0 / sr)
                   : 0.0;
    QJsonObject det;
    det.insert(QStringLiteral("deck"), deckId);
    det.insert(QStringLiteral("trigger"), QStringLiteral("user"));
    det.insert(QStringLiteral("path"), filePath);
    det.insert(QStringLiteral("codec"), QFileInfo(filePath).suffix().toLower());
    det.insert(QStringLiteral("sample_rate_hz"), sr);
    det.insert(QStringLiteral("channels"), static_cast<int>(info.channels));
    det.insert(QStringLiteral("duration_ms_track"), durMs);
    log::LogService::instance().log(
        "Deck", "LoadTrack", "Success",
        QString("Loaded %1 into Deck %2")
            .arg(QFileInfo(filePath).fileName(), deckId),
        "File", filePath,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
        QString(), QString(), 0, loadMs);
  } else {
    const bool locked = d->isLocked();
    const auto openStatus = d->lastOpenStatus();
    const QString decErr = QString::fromStdString(d->lastOpenError());
    const bool isSymErr =
        decErr.contains(QStringLiteral("Symbolic link"), Qt::CaseInsensitive);
    const auto rejCodec =
        engine::decoder::detectRejectedCodecFromError(d->lastOpenError());
    const bool isNonStereoErr =
        decErr.contains(QStringLiteral("Non-stereo"), Qt::CaseInsensitive) ||
        decErr.contains(QStringLiteral("AUD-10"), Qt::CaseInsensitive);
    const bool isTimeoutErr =
        (openStatus == engine::decoder::OpenStatus::TimedOut);

    int32_t errCode = log::ErrorCode::TrackOpenFailed;
    QString stage = QStringLiteral("open");
    QString reason = QStringLiteral("open_failed");
    QString summaryParen = QStringLiteral("open failed");
    QString uiMsg;
    const QString fileName = QFileInfo(filePath).fileName();

    if (locked) {
      errCode = log::ErrorCode::DeckLockedOperationRejected;
      stage = QStringLiteral("deck_lock_check");
      reason = QStringLiteral("deck_locked");
      summaryParen = QStringLiteral("deck locked");
      uiMsg = tr("Deck %1 is locked. Unlock it to load a track.")
                  .arg(deckId);
    } else if (isSymErr) {
      errCode = log::ErrorCode::TrackSymlinkRejected;
      stage = QStringLiteral("symlink_check");
      reason = QStringLiteral("symlink_rejected");
      summaryParen = QStringLiteral("symbolic link rejected");
      uiMsg = tr("Cannot load '%1' into Deck %2: symbolic links are not "
                 "allowed (Error %3).")
                  .arg(fileName, deckId)
                  .arg(errCode);
    } else if (rejCodec != engine::decoder::RejectedAudioCodec::None) {
      errCode = engine::decoder::rejectedCodecErrorCode(
          rejCodec, log::ErrorCode::TrackOpenFailed);
      stage = QStringLiteral("codec_check");
      reason = QString::fromLatin1(
          engine::decoder::rejectedCodecLogReason(rejCodec));
      if (rejCodec == engine::decoder::RejectedAudioCodec::Wma) {
        summaryParen = QStringLiteral("WMA codec unsupported");
        uiMsg = tr("Cannot load '%1' into Deck %2: WMA audio format is not "
                   "supported due to licensing policy (Error %3).")
                    .arg(fileName, deckId)
                    .arg(errCode);
      } else if (rejCodec == engine::decoder::RejectedAudioCodec::Dsd) {
        summaryParen = QStringLiteral("DSD codec unsupported");
        uiMsg = tr("Cannot load '%1' into Deck %2: DSD audio format is not "
                   "supported (Error %3).")
                    .arg(fileName, deckId)
                    .arg(errCode);
      } else {
        summaryParen = QStringLiteral("AAC codec unsupported");
        uiMsg = tr("Cannot load '%1' into Deck %2: AAC audio format is not "
                   "supported due to licensing policy (Error %3).")
                    .arg(fileName, deckId)
                    .arg(errCode);
      }
    } else if (isNonStereoErr) {
      errCode = log::ErrorCode::TrackNonStereoRejected;
      stage = QStringLiteral("format_check");
      reason = QStringLiteral("non_stereo_rejected");
      summaryParen = QStringLiteral("non-stereo rejected");
      uiMsg = tr("Cannot load '%1' into Deck %2: only 2-channel stereo audio "
                 "is supported (Error %3).")
                  .arg(fileName, deckId)
                  .arg(errCode);
    } else if (isTimeoutErr) {
      errCode = log::ErrorCode::TrackOpenTimeout;
      stage = QStringLiteral("open_timeout");
      reason = QStringLiteral("open_timeout");
      summaryParen = QStringLiteral("open timed out");
      uiMsg = tr("Cannot load '%1' into Deck %2: decoder open timed out (Error "
                 "%3).")
                  .arg(fileName, deckId)
                  .arg(errCode);
    } else {
      uiMsg = tr("Failed to open '%1' into Deck %2 (Error %3: file may be "
                 "corrupt, unsupported, or unreadable).")
                  .arg(fileName, deckId)
                  .arg(errCode);
    }

    QJsonObject det;
    det.insert(QStringLiteral("deck"), deckId);
    det.insert(QStringLiteral("trigger"), QStringLiteral("user"));
    det.insert(QStringLiteral("path"), filePath);
    det.insert(QStringLiteral("stage"), stage);
    det.insert(QStringLiteral("reason"), reason);
    det.insert(QStringLiteral("deck_locked"), locked);
    det.insert(QStringLiteral("is_symlink"), isSymErr);
    det.insert(QStringLiteral("file_exists"), QFileInfo::exists(filePath));
    det.insert(QStringLiteral("retried"), false);
    if (!decErr.isEmpty()) {
      det.insert(QStringLiteral("decoder_error"), decErr);
    }
    log::LogService::instance().log(
        "Deck", "LoadTrack", "Failed",
        QString("Failed to load %1 into Deck %2 (%3)")
            .arg(fileName, deckId, summaryParen),
        "File", filePath,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
        QString(), QString(), errCode, loadMs);
    recordTrackLoadFailure(deckId, filePath, errCode, uiMsg);
  }
  if (holdSeq != 0 && m_deckManager->activeHoldSeq() == holdSeq) {
    m_deckManager->releaseRateChangeHold(holdSeq);
  }
  return ok;
}

std::vector<EngineController::ExcludedUnsupportedEntry>
EngineController::collectExcludedUnsupportedAudio(
    const QString &folderPath) const {
  std::vector<ExcludedUnsupportedEntry> excluded;
  QDir dir(folderPath);
  const QFileInfoList allEntries = dir.entryInfoList(QDir::Files, QDir::Name);
  for (const auto &fi : allEntries) {
    if (fi.fileName().startsWith(QStringLiteral(".desk32"))) {
      continue;
    }
    if (fi.isSymLink() || detectSymlinkOnLoadPath(fi.filePath())) {
      continue;
    }
    const QString extLower = fi.suffix().toLower();
    if (engine::session::FolderSession::isKnownUnsupportedAudioExtension(
            extLower)) {
      excluded.push_back({fi.fileName(), extLower});
    }
  }
  return excluded;
}

void EngineController::logFolderEnumerationExcluded(
    const QString &deckId, const QString &folderPath,
    const std::vector<ExcludedUnsupportedEntry> &excluded) const {
  if (excluded.empty()) {
    return;
  }
  QJsonArray exclArr;
  QStringList exclNames;
  exclNames.reserve(static_cast<int>(excluded.size()));
  for (const auto &ex : excluded) {
    QJsonObject item;
    item.insert(QStringLiteral("file_name"), ex.fileName);
    item.insert(QStringLiteral("extension"), ex.extension);
    exclArr.append(item);
    exclNames.append(ex.fileName);
  }
  QJsonObject exclDet;
  exclDet.insert(QStringLiteral("deck"), deckId);
  exclDet.insert(QStringLiteral("folder_path"), folderPath);
  exclDet.insert(QStringLiteral("excluded_count"),
                 static_cast<int>(excluded.size()));
  exclDet.insert(QStringLiteral("excluded_files"), exclArr);
  exclDet.insert(QStringLiteral("reason"),
                 QStringLiteral("unsupported_format"));
  log::LogService::instance().log(
      "FolderSession", "EnumerationExcluded", "Warning",
      QString("Excluded %1 unsupported audio file(s) during folder session "
              "enumeration in Deck %2: %3")
          .arg(excluded.size())
          .arg(deckId, exclNames.join(QStringLiteral(", "))),
      "Folder", folderPath,
      QString::fromUtf8(QJsonDocument(exclDet).toJson(QJsonDocument::Compact)),
      QString(), QString(), log::ErrorCode::FolderSessionEnumerationExcluded,
      0.0);
}

void EngineController::emitFolderEnumerationNotice(
    const QString &deckId, const QString &folderPath, size_t trackCount,
    const std::vector<ExcludedUnsupportedEntry> &excluded) {
  if (excluded.empty()) {
    return;
  }
  constexpr int kMaxPreviewNames = 5;
  QStringList previewNames;
  const int totalExcl = static_cast<int>(excluded.size());
  const int showCount = std::min(totalExcl, kMaxPreviewNames);
  previewNames.reserve(showCount);
  for (int k = 0; k < showCount; ++k) {
    previewNames.append(excluded[static_cast<size_t>(k)].fileName);
  }
  QString fileListStr = previewNames.join(QStringLiteral(", "));
  if (totalExcl > kMaxPreviewNames) {
    fileListStr += tr(" (+%1 more)").arg(totalExcl - kMaxPreviewNames);
  }
  const QString noticeMsg =
      tr("Started folder session in Deck %1 with %2 track(s). %3 file(s) were "
         "not included (unsupported format): %4.")
          .arg(deckId)
          .arg(trackCount)
          .arg(totalExcl)
          .arg(fileListStr);
  emit folderSessionNotice(deckId, folderPath,
                           log::ErrorCode::FolderSessionEnumerationExcluded,
                           noticeMsg);
}

bool EngineController::startFolderSession(const QString &deckId,
                                          const QString &folderPath,
                                          const QStringList &fileNames) {
  if (!m_deckManager || deckId.isEmpty())
    return false;
  char id = deckId.toUpper().at(0).toLatin1();
  auto *d = m_deckManager->deck(id);
  if (!d)
    return false;

  if (rejectOperationIfDeckLocked(deckId, QStringLiteral("StartFolderSession"),
                                  folderPath)) {
    return false;
  }

  QString symPath;
  QString symTarget;
  if (detectSymlinkOnLoadPath(folderPath, &symPath, &symTarget)) {
    QJsonObject det;
    det.insert(QStringLiteral("deck"), deckId);
    det.insert(QStringLiteral("trigger"), QStringLiteral("user"));
    det.insert(QStringLiteral("folder_path"), folderPath);
    det.insert(QStringLiteral("stage"), QStringLiteral("symlink_check"));
    det.insert(QStringLiteral("reason"), QStringLiteral("symlink_rejected"));
    det.insert(QStringLiteral("is_symlink"), true);
    if (!symPath.isEmpty()) {
      det.insert(QStringLiteral("symlink_path"), symPath);
    }
    if (!symTarget.isEmpty()) {
      det.insert(QStringLiteral("symlink_target"), symTarget);
    }
    det.insert(QStringLiteral("file_exists"), QFileInfo::exists(folderPath));
    log::LogService::instance().log(
        "FolderSession", "StartSession", "Failed",
        QString("Rejected symbolic link folder for Deck %1: %2 (symbolic links "
                "cannot be loaded)")
            .arg(deckId, folderPath),
        "Folder", folderPath,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
        QString(), QString(), log::ErrorCode::TrackSymlinkRejected, 0.0);
    const QString uiMsg =
        tr("Cannot start folder session in Deck %1: symbolic links are not "
           "allowed (%2, Error %3).")
            .arg(deckId, QFileInfo(stripTrailingSlashes(folderPath)).fileName())
            .arg(log::ErrorCode::TrackSymlinkRejected);
    recordTrackLoadFailure(deckId, folderPath,
                           log::ErrorCode::TrackSymlinkRejected, uiMsg);
    return false;
  }

  QFileInfo folderInfo(folderPath);
  if (folderInfo.fileName().startsWith(QStringLiteral(".desk32"))) {
    QJsonObject det;
    det.insert(QStringLiteral("deck"), deckId);
    det.insert(QStringLiteral("trigger"), QStringLiteral("user"));
    det.insert(QStringLiteral("folder_path"), folderPath);
    det.insert(QStringLiteral("stage"),
               QStringLiteral("workspace_containment_check"));
    det.insert(QStringLiteral("reason"),
               QStringLiteral("reserved_internal_folder"));
    log::LogService::instance().log(
        "FolderSession", "StartSession", "Failed",
        QString("Blocked folder session on reserved internal folder: %1")
            .arg(folderPath),
        "Folder", folderPath,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
        QString(), QString(), log::ErrorCode::WorkspaceContainmentViolation,
        0.0);
    const QString uiMsg =
        tr("Cannot start folder session in Deck %1: internal '.desk32' folder "
           "is reserved (Error %2).")
            .arg(deckId)
            .arg(log::ErrorCode::WorkspaceContainmentViolation);
    recordTrackLoadFailure(deckId, folderPath,
                           log::ErrorCode::WorkspaceContainmentViolation,
                           uiMsg);
    return false;
  }
  QString blockReason;
  if (engine::workspace::WorkspaceManager::instance()
          .isPathBlockedByLockedWorkspace(folderPath, &blockReason)) {
    log::LogService::instance().log(
        "FolderSession", "StartSession", "Failed",
        QString("Blocked folder session in locked workspace: %1")
            .arg(folderPath),
        "Folder", folderPath,
        QString("{\"deck\":\"%1\",\"stage\":\"workspace_lock_check\","
                "\"reason\":\"workspace_locked\"}")
            .arg(deckId),
        QString(), QString(), log::ErrorCode::WorkspaceLockedAccessDenied, 0.0);
    const QString uiMsg =
        blockReason.isEmpty()
            ? tr("Cannot start folder session in Deck %1: folder belongs to a "
                 "locked workspace (Error %2).")
                  .arg(deckId)
                  .arg(log::ErrorCode::WorkspaceLockedAccessDenied)
            : blockReason;
    recordTrackLoadFailure(deckId, folderPath,
                           log::ErrorCode::WorkspaceLockedAccessDenied, uiMsg);
    return false;
  }

  std::vector<std::string> files;
  std::vector<ExcludedUnsupportedEntry> excludedUnsupported;
  int skippedSymlinks = 0;
  QDir dir(folderPath);
  if (fileNames.isEmpty()) {
    QStringList nameFilters;
    nameFilters << "*.flac" << "*.wav" << "*.mp3" << "*.ogg" << "*.opus"
                << "*.m4a" << "*.aif" << "*.aiff" << "*.wv"
                << "*.FLAC" << "*.WAV" << "*.MP3" << "*.OGG" << "*.OPUS"
                << "*.M4A" << "*.AIF" << "*.AIFF" << "*.WV";
    QFileInfoList entries = dir.entryInfoList(nameFilters, QDir::Files);
    for (const auto &fi : entries) {
      if (fi.fileName().startsWith(QStringLiteral(".desk32"))) {
        continue;
      }
      if (fi.isSymLink() || detectSymlinkOnLoadPath(fi.filePath())) {
        ++skippedSymlinks;
        continue;
      }
      files.push_back(fi.fileName().toStdString());
    }

    excludedUnsupported = collectExcludedUnsupportedAudio(folderPath);
  } else {
    for (const auto &fn : fileNames) {
      if (fn.startsWith(QStringLiteral(".desk32"))) {
        continue;
      }
      const QString fullPath = dir.filePath(fn);
      if (QFileInfo(fullPath).isSymLink() ||
          detectSymlinkOnLoadPath(fullPath)) {
        ++skippedSymlinks;
        continue;
      }
      files.push_back(fn.toStdString());
    }
  }

  if (fileNames.isEmpty()) {
    logFolderEnumerationExcluded(deckId, folderPath, excludedUnsupported);
  }

  const uint32_t holdSeq = beginTransportFadeOutHold(id);
  bool ok = d->startFolderSession(folderPath.toStdString(), files,
                                  m_deckManager->graphRate());
  if (ok) {
    clearTrackLoadFailure();
    if (m_waveformExtractor && !d->trackInfo().path.empty()) {
      m_waveformExtractor->requestWaveform(d->trackInfo().path);
    }
    if (const auto *ra = d->folderSession().readAheadTrack()) {
      if (m_waveformExtractor && !ra->path.empty()) {
        m_waveformExtractor->requestWaveform(ra->path);
      }
    }
    if (m_deckManager->activeDeckId() == id) {
      followActiveDeckSampleRateIfDirectMode();
      updateSourceBitDepthFromActiveDeck();
      if (m_pipeline) {
        m_pipeline->invalidateLevel1Measurement();
        m_pipeline->setTransportStopped(true);
        m_pipeline->resetTruePeakHold();
      }
    }
    emit deckStateChanged(deckId);
    emit diagnosticsChanged();
    const auto &fs = d->folderSession();
    const QString firstPath =
        fs.currentTrack() ? QString::fromStdString(fs.currentTrack()->path)
                          : QString();
    QJsonObject det;
    det.insert(QStringLiteral("deck"), deckId);
    det.insert(QStringLiteral("folder_session_id"),
               static_cast<qint64>(fs.sessionId()));
    det.insert(QStringLiteral("trigger"), QStringLiteral("user"));
    det.insert(QStringLiteral("folder_path"), folderPath);
    det.insert(QStringLiteral("track_count"),
               static_cast<int>(fs.tracks().size()));
    det.insert(QStringLiteral("excluded_unsupported_count"),
               static_cast<int>(excludedUnsupported.size()));
    det.insert(QStringLiteral("first_track_path"), firstPath);
    log::LogService::instance().log(
        "FolderSession", "StartSession", "Success",
        QString("Started folder session in Deck %1 with %2 tracks")
            .arg(deckId)
            .arg(fs.tracks().size()),
        "Folder", folderPath,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)));
    emitFolderEnumerationNotice(deckId, folderPath, fs.tracks().size(),
                                excludedUnsupported);
  } else {
    const bool locked = d->isLocked();
    const bool onlySymlinks = (files.empty() && skippedSymlinks > 0);
    const bool noSupportedFiles = (files.empty() && skippedSymlinks == 0);
    const QString decErr = QString::fromStdString(d->lastOpenError());
    const auto rejCodec =
        engine::decoder::detectRejectedCodecFromError(d->lastOpenError());
    const bool isNonStereoErr =
        decErr.contains(QStringLiteral("Non-stereo"), Qt::CaseInsensitive) ||
        decErr.contains(QStringLiteral("AUD-10"), Qt::CaseInsensitive);
    int32_t errCode = log::ErrorCode::TrackOpenFailed;
    QString stage = QStringLiteral("open");
    QString reason = QStringLiteral("open_failed");
    QString logMsg = QString("Failed to start folder session in Deck %1 for %2")
                         .arg(deckId, folderPath);
    QString uiMsg;

    if (locked) {
      errCode = log::ErrorCode::DeckLockedOperationRejected;
      stage = QStringLiteral("deck_lock_check");
      reason = QStringLiteral("deck_locked");
      logMsg =
          QString("Rejected folder session start on locked Deck %1: %2")
              .arg(deckId, folderPath);
      uiMsg = tr("Deck %1 is locked. Unlock it to start a folder session.")
                  .arg(deckId);
    } else if (onlySymlinks) {
      errCode = log::ErrorCode::TrackSymlinkRejected;
      stage = QStringLiteral("symlink_check");
      reason = QStringLiteral("symlink_rejected");
      logMsg = QString("Rejected folder session in Deck %1 for %2 (%3 symbolic "
                       "link(s) excluded; no regular audio files)")
                   .arg(deckId, folderPath)
                   .arg(skippedSymlinks);
      uiMsg = tr("Cannot start folder session in Deck %1: %2 symbolic link(s) "
                 "were rejected and no regular audio files remain (Error %3).")
                  .arg(deckId)
                  .arg(skippedSymlinks)
                  .arg(errCode);
    } else if (noSupportedFiles) {
      errCode = log::ErrorCode::FolderSessionNoSupportedAudioFiles;
      stage = QStringLiteral("enumeration");
      reason = QStringLiteral("no_supported_audio_files");
      const QString folderName =
          QFileInfo(stripTrailingSlashes(folderPath)).fileName();
      if (!excludedUnsupported.empty()) {
        logMsg =
            QString("Rejected folder session in Deck %1 for %2: no playable "
                    "audio files found (%3 unsupported file(s) excluded)")
                .arg(deckId, folderPath)
                .arg(excludedUnsupported.size());
        uiMsg = tr("Cannot start folder session in Deck %1: no playable audio "
                   "files found in '%2'. %3 file(s) were excluded (unsupported "
                   "format) (Error %4).")
                    .arg(deckId, folderName)
                    .arg(excludedUnsupported.size())
                    .arg(errCode);
      } else {
        logMsg = QString("Rejected folder session in Deck %1 for %2: no "
                         "playable audio files found")
                     .arg(deckId, folderPath);
        uiMsg = tr("Cannot start folder session in Deck %1: no playable audio "
                   "files found in '%2' (Error %3).")
                    .arg(deckId, folderName)
                    .arg(errCode);
      }
    } else if (rejCodec != engine::decoder::RejectedAudioCodec::None) {
      errCode = engine::decoder::rejectedCodecErrorCode(
          rejCodec, log::ErrorCode::TrackOpenFailed);
      stage = QStringLiteral("codec_check");
      reason = QString::fromLatin1(
          engine::decoder::rejectedCodecLogReason(rejCodec));
      if (rejCodec == engine::decoder::RejectedAudioCodec::Wma) {
        logMsg = QString("Rejected folder session in Deck %1 for %2 (WMA codec "
                         "unsupported)")
                     .arg(deckId, folderPath);
        uiMsg = tr("Cannot start folder session in Deck %1: WMA audio format "
                   "is not supported due to licensing policy (Error %2).")
                    .arg(deckId)
                    .arg(errCode);
      } else if (rejCodec == engine::decoder::RejectedAudioCodec::Dsd) {
        logMsg = QString("Rejected folder session in Deck %1 for %2 (DSD codec "
                         "unsupported)")
                     .arg(deckId, folderPath);
        uiMsg = tr("Cannot start folder session in Deck %1: DSD audio format "
                   "is not supported (Error %2).")
                    .arg(deckId)
                    .arg(errCode);
      } else {
        logMsg = QString("Rejected folder session in Deck %1 for %2 (AAC codec "
                         "unsupported)")
                     .arg(deckId, folderPath);
        uiMsg = tr("Cannot start folder session in Deck %1: AAC audio format "
                   "is not supported due to licensing policy (Error %2).")
                    .arg(deckId)
                    .arg(errCode);
      }
    } else if (isNonStereoErr) {
      errCode = log::ErrorCode::TrackNonStereoRejected;
      stage = QStringLiteral("format_check");
      reason = QStringLiteral("non_stereo_rejected");
      logMsg = QString("Rejected folder session in Deck %1 for %2 (non-stereo "
                       "audio rejected)")
                   .arg(deckId, folderPath);
      uiMsg = tr("Cannot start folder session in Deck %1: only 2-channel "
                 "stereo audio is supported (Error %2).")
                  .arg(deckId)
                  .arg(errCode);
    } else {
      uiMsg =
          tr("Failed to start folder session in Deck %1 for '%2' (Error %3).")
              .arg(deckId,
                   QFileInfo(stripTrailingSlashes(folderPath)).fileName())
              .arg(errCode);
    }

    QJsonObject det;
    det.insert(QStringLiteral("deck"), deckId);
    det.insert(QStringLiteral("trigger"), QStringLiteral("user"));
    det.insert(QStringLiteral("folder_path"), folderPath);
    det.insert(QStringLiteral("stage"), stage);
    det.insert(QStringLiteral("reason"), reason);
    det.insert(QStringLiteral("deck_locked"), locked);
    det.insert(QStringLiteral("is_symlink"), onlySymlinks);
    det.insert(QStringLiteral("skipped_symlinks"), skippedSymlinks);
    det.insert(QStringLiteral("candidate_count"),
               static_cast<int>(files.size()));
    det.insert(QStringLiteral("excluded_unsupported_count"),
               static_cast<int>(excludedUnsupported.size()));
    log::LogService::instance().log(
        "FolderSession", "StartSession", "Failed", logMsg, "Folder", folderPath,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
        QString(), QString(), errCode, 0.0);
    recordTrackLoadFailure(deckId, folderPath, errCode, uiMsg);
  }
  if (holdSeq != 0 && m_deckManager->activeHoldSeq() == holdSeq) {
    m_deckManager->releaseRateChangeHold(holdSeq);
  }
  return ok;
}

bool EngineController::startFolderSessionFromDeck(const QString &deckId) {
  if (!m_deckManager || deckId.isEmpty())
    return false;
  char id = deckId.toUpper().at(0).toLatin1();
  auto *d = m_deckManager->deck(id);
  if (!d)
    return false;

  const QString currentPath = QString::fromStdString(d->trackInfo().path);
  const QString folderPath =
      currentPath.isEmpty() ? QString() : QFileInfo(currentPath).absolutePath();
  if (rejectOperationIfDeckLocked(
          deckId, QStringLiteral("StartFolderSessionFromDeck"), folderPath)) {
    return false;
  }
  if (folderPath.isEmpty() || engine::workspace::WorkspaceManager::instance()
                                  .isPathBlockedByLockedWorkspace(folderPath)) {
    return false;
  }

  const auto excludedUnsupported = collectExcludedUnsupportedAudio(folderPath);
  logFolderEnumerationExcluded(deckId, folderPath, excludedUnsupported);

  const uint32_t holdSeq = beginTransportFadeOutHold(id);
  bool ok = d->startFolderSessionFromCurrentTrack(m_deckManager->graphRate());
  if (ok) {
    clearTrackLoadFailure();
    if (m_waveformExtractor && !d->trackInfo().path.empty()) {
      m_waveformExtractor->requestWaveform(d->trackInfo().path);
    }
    if (const auto *ra = d->folderSession().readAheadTrack()) {
      if (m_waveformExtractor && !ra->path.empty()) {
        m_waveformExtractor->requestWaveform(ra->path);
      }
    }
    if (m_deckManager->activeDeckId() == id) {
      followActiveDeckSampleRateIfDirectMode();
      updateSourceBitDepthFromActiveDeck();
      if (m_pipeline) {
        m_pipeline->invalidateLevel1Measurement();
        m_pipeline->setTransportStopped(true);
        m_pipeline->resetTruePeakHold();
      }
    }
    emit deckStateChanged(deckId);
    emit diagnosticsChanged();
    const auto &fs = d->folderSession();
    QJsonObject det;
    det.insert(QStringLiteral("deck"), deckId);
    det.insert(QStringLiteral("folder_session_id"),
               static_cast<qint64>(fs.sessionId()));
    det.insert(QStringLiteral("trigger"), QStringLiteral("user"));
    det.insert(QStringLiteral("folder_path"), folderPath);
    det.insert(QStringLiteral("track_count"),
               static_cast<int>(fs.tracks().size()));
    det.insert(QStringLiteral("excluded_unsupported_count"),
               static_cast<int>(excludedUnsupported.size()));
    log::LogService::instance().log(
        "FolderSession", "StartFromDeck", "Success",
        QString(
            "Started folder session from loaded track in Deck %1 (%2 tracks)")
            .arg(deckId)
            .arg(fs.tracks().size()),
        "Folder", folderPath,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)));
    emitFolderEnumerationNotice(deckId, folderPath, fs.tracks().size(),
                                excludedUnsupported);
  } else if (d->isOpen()) {
    const QString decErr = QString::fromStdString(d->lastOpenError());
    const int32_t errCode =
        d->isLocked()
            ? log::ErrorCode::DeckLockedOperationRejected
            : engine::decoder::rejectedCodecErrorCodeFromError(
                  d->lastOpenError(), log::ErrorCode::TrackOpenFailed);
    QJsonObject det;
    det.insert(QStringLiteral("deck"), deckId);
    det.insert(QStringLiteral("folder_path"), folderPath);
    det.insert(QStringLiteral("excluded_unsupported_count"),
               static_cast<int>(excludedUnsupported.size()));
    if (!decErr.isEmpty()) {
      det.insert(QStringLiteral("decoder_error"), decErr);
    }
    log::LogService::instance().log(
        "FolderSession", "StartFromDeck", "Failed",
        QString("Failed to start folder session from Deck %1 for %2")
            .arg(deckId, folderPath),
        "Folder", folderPath,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
        QString(), QString(), errCode, 0.0);
    recordTrackLoadFailure(
        deckId, folderPath, errCode,
        tr("Failed to start folder session in Deck %1 for '%2' (Error %3).")
            .arg(deckId, folderPath)
            .arg(errCode));
  }
  if (holdSeq != 0 && m_deckManager->activeHoldSeq() == holdSeq) {
    m_deckManager->releaseRateChangeHold(holdSeq);
  }
  return ok;
}

bool EngineController::advanceFolderNext(const QString &deckId) {
  if (!m_deckManager || deckId.isEmpty())
    return false;
  char id = deckId.toUpper().at(0).toLatin1();
  auto *d = m_deckManager->deck(id);
  if (!d)
    return false;

  const auto &fsBefore = d->folderSession();
  const int idxFrom = static_cast<int>(fsBefore.currentIndex());
  const std::string pathFrom =
      fsBefore.currentTrack() ? fsBefore.currentTrack()->path : std::string();

  const uint32_t holdSeq = beginTransportFadeOutHold(id);
  bool ok = d->advanceFolderNext();
  const auto &fsAfter = d->folderSession();
  const int idxTo = static_cast<int>(fsAfter.currentIndex());
  const std::string pathTo =
      fsAfter.currentTrack() ? fsAfter.currentTrack()->path : std::string();

  if (ok) {
    (void)d->checkAndResetTrackChanged();
    if (m_waveformExtractor && !d->trackInfo().path.empty()) {
      m_waveformExtractor->requestWaveform(d->trackInfo().path);
    }
    if (const auto *ra = fsAfter.readAheadTrack()) {
      if (m_waveformExtractor && !ra->path.empty()) {
        m_waveformExtractor->requestWaveform(ra->path);
      }
    }
    if (m_deckManager->activeDeckId() == id) {
      followActiveDeckSampleRateIfDirectMode();
      updateSourceBitDepthFromActiveDeck();
      if (m_pipeline) {
        m_pipeline->invalidateLevel1Measurement();
        const bool isStopped =
            (d->state() == engine::deck::TransportState::Stopped);
        m_pipeline->setTransportStopped(isStopped);
        if (isStopped) {
          m_pipeline->resetTruePeakHold();
        }
      }
    }
  }
  if (holdSeq != 0 && m_deckManager->activeHoldSeq() == holdSeq) {
    m_deckManager->releaseRateChangeHold(holdSeq);
  }

  QJsonObject det;
  det.insert(QStringLiteral("deck"), deckId);
  det.insert(QStringLiteral("trigger"), QStringLiteral("user"));
  det.insert(QStringLiteral("track_index_from"), idxFrom);
  det.insert(QStringLiteral("track_index_to"), idxTo);
  det.insert(QStringLiteral("path_from"), QString::fromStdString(pathFrom));
  det.insert(QStringLiteral("path_to"), QString::fromStdString(pathTo));
  log::LogService::instance().log(
      "FolderSession", "AdvanceNext", ok ? "Success" : "Info",
      ok ? QString("Manual folder next in Deck %1 [%2 -> %3]")
               .arg(deckId)
               .arg(idxFrom)
               .arg(idxTo)
         : QString("Folder next reached end in Deck %1").arg(deckId),
      "Deck", deckId,
      QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)));

  emit deckStateChanged(deckId);
  return ok;
}

bool EngineController::retreatFolderPrevious(const QString &deckId) {
  if (!m_deckManager || deckId.isEmpty())
    return false;
  char id = deckId.toUpper().at(0).toLatin1();
  auto *d = m_deckManager->deck(id);
  if (!d)
    return false;

  const auto &fsBefore = d->folderSession();
  const int idxFrom = static_cast<int>(fsBefore.currentIndex());
  const std::string pathFrom =
      fsBefore.currentTrack() ? fsBefore.currentTrack()->path : std::string();

  const uint32_t holdSeq = beginTransportFadeOutHold(id);
  bool ok = d->retreatFolderPrevious();
  const auto &fsAfter = d->folderSession();
  const int idxTo = static_cast<int>(fsAfter.currentIndex());
  const std::string pathTo =
      fsAfter.currentTrack() ? fsAfter.currentTrack()->path : std::string();

  if (ok) {
    (void)d->checkAndResetTrackChanged();
    if (m_waveformExtractor && !d->trackInfo().path.empty()) {
      m_waveformExtractor->requestWaveform(d->trackInfo().path);
    }
    if (const auto *ra = fsAfter.readAheadTrack()) {
      if (m_waveformExtractor && !ra->path.empty()) {
        m_waveformExtractor->requestWaveform(ra->path);
      }
    }
    if (m_deckManager->activeDeckId() == id) {
      followActiveDeckSampleRateIfDirectMode();
      updateSourceBitDepthFromActiveDeck();
      if (m_pipeline) {
        m_pipeline->invalidateLevel1Measurement();
        const bool isStopped =
            (d->state() == engine::deck::TransportState::Stopped);
        m_pipeline->setTransportStopped(isStopped);
        if (isStopped) {
          m_pipeline->resetTruePeakHold();
        }
      }
    }
  }
  if (holdSeq != 0 && m_deckManager->activeHoldSeq() == holdSeq) {
    m_deckManager->releaseRateChangeHold(holdSeq);
  }

  QJsonObject det;
  det.insert(QStringLiteral("deck"), deckId);
  det.insert(QStringLiteral("trigger"), QStringLiteral("user"));
  det.insert(QStringLiteral("track_index_from"), idxFrom);
  det.insert(QStringLiteral("track_index_to"), idxTo);
  det.insert(QStringLiteral("path_from"), QString::fromStdString(pathFrom));
  det.insert(QStringLiteral("path_to"), QString::fromStdString(pathTo));
  log::LogService::instance().log(
      "FolderSession", "RetreatPrevious", ok ? "Success" : "Info",
      ok ? QString("Manual folder previous in Deck %1 [%2 -> %3]")
               .arg(deckId)
               .arg(idxFrom)
               .arg(idxTo)
         : QString("Folder previous at start in Deck %1").arg(deckId),
      "Deck", deckId,
      QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)));

  emit deckStateChanged(deckId);
  return ok;
}

void EngineController::setGeqBandGain(int bandIndex, double gainDb) {
  if (m_pipeline) {
    // P0-21: Continuous slider parameter update exclusively via lock-free
    // DspParameterMailbox
    m_pipeline->paramMailbox().setGeqBandGain(static_cast<size_t>(bandIndex),
                                              static_cast<float>(gainDb));
  }
  // Update Control Thread local UI Snapshot
  m_uiGeq.setBandGain(static_cast<size_t>(bandIndex), gainDb);
  if (!m_applyingDspPreset &&
      m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }
  notifyManualDspParamChanged();
  emit geqParametersChanged();
}

void EngineController::setGeqBandEnabled(int bandIndex, bool enabled) {
  if (bandIndex < 0 || bandIndex >= 32)
    return;
  if (m_pipeline) {
    m_pipeline->paramMailbox().setGeqBandEnabled(static_cast<size_t>(bandIndex),
                                                 enabled);
  }
  m_uiGeq.setBandEnabled(static_cast<size_t>(bandIndex), enabled);
  if (!m_applyingDspPreset &&
      m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }
  notifyManualDspParamChanged();
  emit geqParametersChanged();
}

bool EngineController::isGeqBandEnabled(int bandIndex) const {
  return (bandIndex >= 0 && bandIndex < 32)
             ? m_uiGeq.isBandEnabled(static_cast<size_t>(bandIndex))
             : false;
}

double EngineController::getGeqBandGain(int bandIndex) {
  return (bandIndex >= 0 && bandIndex < 32)
             ? m_uiGeq.bandGain(static_cast<size_t>(bandIndex))
             : 0.0;
}

void EngineController::resetAllGeqBands() {
  if (m_pipeline) {
    // P0-21: Atomic batch reset exclusively via DspParameterMailbox
    m_pipeline->paramMailbox().resetAllGeqBands();
  }
  m_uiGeq.resetAllBands();
  if (!m_applyingDspPreset &&
      m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }
  notifyManualDspParamChanged();
  emit geqParametersChanged();
  log::LogService::instance().log("DSP", "ResetGEQ", "Success",
                                  "Reset all 32 GEQ bands to 0 dB", "DSPNode",
                                  "GEQ");
}

QVariantList EngineController::getGeqCurve(int numPoints) {
  QVariantList list;
  if (numPoints < 2)
    return list;

  std::vector<double> freqs;
  freqs.reserve(static_cast<size_t>(numPoints) + GraphicEQ::NUM_BANDS);

  for (int i = 0; i < numPoints; ++i) {
    // Logarithmically spaced frequencies between 16.0 Hz and 20000.0 Hz
    double f = 16.0 * std::pow(20000.0 / 16.0,
                               static_cast<double>(i) / (numPoints - 1));
    freqs.push_back(f);
  }
  // Explicitly add exact center frequencies of all bands so each peak is
  // perfectly represented
  for (size_t b = 0; b < GraphicEQ::NUM_BANDS; ++b) {
    freqs.push_back(m_uiGeq.bandFrequency(b));
  }
  std::sort(freqs.begin(), freqs.end());
  freqs.erase(
      std::unique(freqs.begin(), freqs.end(),
                  [](double a, double b) { return std::abs(a - b) < 1e-4; }),
      freqs.end());

  std::vector<double> outDb;
  m_uiGeq.calculateResponseCurve(freqs, outDb, true);

  for (size_t i = 0; i < freqs.size(); ++i) {
    QVariantMap pt;
    pt["f"] = freqs[i];
    pt["db"] = outDb[i];
    list.append(pt);
  }
  return list;
}

QVariantMap EngineController::getPeqBand(bool isRightChannel, int bandIndex) {
  QVariantMap map;
  if (bandIndex < 0 ||
      bandIndex >= static_cast<int>(ParametricEQ::BANDS_PER_CHANNEL))
    return map;

  const auto &band = isRightChannel
                         ? m_uiPeq.rightBand(static_cast<size_t>(bandIndex))
                         : m_uiPeq.leftBand(static_cast<size_t>(bandIndex));
  map["index"] = bandIndex;
  map["channel"] = isRightChannel ? "Right" : "Left";
  map["enabled"] = band.enabled;
  map["type"] = static_cast<int>(band.type);
  map["frequency"] = band.frequency;
  map["gainDb"] = band.gainDb;
  map["q"] = band.Q;
  return map;
}

void EngineController::setPeqBand(bool isRightChannel, int bandIndex,
                                  double frequency, double gainDb, double q,
                                  int filterType, bool enabled) {
  if (bandIndex < 0 ||
      bandIndex >= static_cast<int>(ParametricEQ::BANDS_PER_CHANNEL))
    return;

  if (m_pipeline) {
    // P0-21: Continuous parameter update exclusively via lock-free
    // DspParameterMailbox
    m_pipeline->paramMailbox().setPeqBand(
        static_cast<size_t>(bandIndex), isRightChannel ? 1 : 0,
        static_cast<float>(frequency), static_cast<float>(gainDb),
        static_cast<float>(q), static_cast<uint8_t>(filterType), enabled);
  }

  ParametricEQ::BandConfig cfg;
  cfg.frequency = frequency;
  cfg.gainDb = gainDb;
  cfg.Q = q;
  cfg.type = static_cast<BiquadFilterType>(std::clamp(filterType, 0, 5));
  cfg.enabled = enabled;

  if (isRightChannel) {
    m_uiPeq.setRightBand(static_cast<size_t>(bandIndex), cfg);
  } else {
    m_uiPeq.setLeftBand(static_cast<size_t>(bandIndex), cfg);
  }
  if (!m_applyingDspPreset &&
      m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }
  notifyManualDspParamChanged();
  emit peqParametersChanged();
}

void EngineController::setPeqBandEnabled(bool isRightChannel, int bandIndex,
                                         bool enabled) {
  if (bandIndex < 0 ||
      bandIndex >= static_cast<int>(ParametricEQ::BANDS_PER_CHANNEL))
    return;

  if (m_pipeline) {
    // P0-21: Update band enable status exclusively via DspParameterMailbox
    m_pipeline->paramMailbox().setPeqBandEnabled(
        static_cast<size_t>(bandIndex), isRightChannel ? 1 : 0, enabled);
  }

  auto cfg = isRightChannel ? m_uiPeq.rightBand(static_cast<size_t>(bandIndex))
                            : m_uiPeq.leftBand(static_cast<size_t>(bandIndex));
  cfg.enabled = enabled;
  if (isRightChannel) {
    m_uiPeq.setRightBand(static_cast<size_t>(bandIndex), cfg);
  } else {
    m_uiPeq.setLeftBand(static_cast<size_t>(bandIndex), cfg);
  }
  if (!m_applyingDspPreset &&
      m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }
  notifyManualDspParamChanged();
  emit peqParametersChanged();
}

void EngineController::setPeqPreampDb(double preampDb) {
  double clamped = std::clamp(preampDb, -24.0, 24.0);
  if (std::abs(clamped) < 1e-6) {
    clamped = 0.0;
  }
  m_uiPeq.setPreampDb(clamped);
  if (m_pipeline) {
    m_pipeline->paramMailbox().setPeqPreampDb(static_cast<float>(clamped));
    m_pipeline->invalidateLevel1Measurement();
  }
  if (m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }
  notifyManualDspParamChanged();
  emit peqParametersChanged();
  emit diagnosticsChanged();
}

void EngineController::setListeningPreampDb(double preampDb) {
  double clamped = std::clamp(preampDb, -24.0, 24.0);
  if (std::abs(clamped) < 1e-6) {
    clamped = 0.0;
  }
  m_uiListeningCorrection.setPreampDb(clamped);
  if (m_pipeline) {
    m_pipeline->paramMailbox().setListeningPreampDb(
        static_cast<float>(clamped));
    m_pipeline->invalidateLevel1Measurement();
  }
  m_listeningPresetName = QStringLiteral("Custom");
  emit listeningPresetChanged(m_listeningPresetName);
  emit peqParametersChanged();
  emit diagnosticsChanged();
}

QVariantList EngineController::getPeqCurve(bool isRightChannel, int numPoints) {
  QVariantList list;
  if (numPoints < 2)
    return list;

  std::vector<double> freqs(static_cast<size_t>(numPoints));
  for (int i = 0; i < numPoints; ++i) {
    freqs[static_cast<size_t>(i)] =
        20.0 *
        std::pow(20000.0 / 20.0, static_cast<double>(i) / (numPoints - 1));
  }

  std::vector<double> leftDb, rightDb;
  m_uiPeq.calculateCompositeResponse(freqs, leftDb, rightDb, true, true);

  const auto &target = isRightChannel ? rightDb : leftDb;
  for (int i = 0; i < numPoints; ++i) {
    QVariantMap pt;
    pt["f"] = freqs[static_cast<size_t>(i)];
    pt["db"] = target[static_cast<size_t>(i)];
    list.append(pt);
  }
  return list;
}

void EngineController::applyPeqPreset(const QString &presetName) {
  const QString trimmed = presetName.trimmed();
  if (trimmed == QLatin1String("Monitor Flat") &&
      m_uiPeq.applyPreset("Monitor Flat")) {
    m_uiPeq.setPreampDb(0.0);
    if (m_pipeline) {
      // P0-21: Publish entire 16-band-per-channel PEQ configuration atomically
      // via Mailbox
      std::array<engine::dsp::ContinuousDspParameters::PeqBandConfig, 24>
          leftBands{};
      std::array<engine::dsp::ContinuousDspParameters::PeqBandConfig, 24>
          rightBands{};
      for (size_t b = 0; b < ParametricEQ::BANDS_PER_CHANNEL; ++b) {
        const auto &l = m_uiPeq.leftBand(b);
        leftBands[b].frequency = static_cast<float>(l.frequency);
        leftBands[b].gainDb = static_cast<float>(l.gainDb);
        leftBands[b].Q = static_cast<float>(l.Q);
        leftBands[b].type = static_cast<uint8_t>(l.type);
        leftBands[b].enabled = l.enabled ? 1 : 0;
        leftBands[b].modified = 1;

        const auto &r = m_uiPeq.rightBand(b);
        rightBands[b].frequency = static_cast<float>(r.frequency);
        rightBands[b].gainDb = static_cast<float>(r.gainDb);
        rightBands[b].Q = static_cast<float>(r.Q);
        rightBands[b].type = static_cast<uint8_t>(r.type);
        rightBands[b].enabled = r.enabled ? 1 : 0;
        rightBands[b].modified = 1;
      }
      m_pipeline->paramMailbox().applyPeqPreset(leftBands, rightBands, 0.0f);
      m_pipeline->invalidateLevel1Measurement();
    }
    if (m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
      syncMasterDspToRenderEngine();
    }
    emit peqParametersChanged();
    emit diagnosticsChanged();
    log::LogService::instance().log("DSP", "ApplyPEQPreset", "Success",
                                    "Applied PEQ Preset: " + trimmed,
                                    "DSPNode", "PEQ");
    return;
  }

  engine::preset::DspPresetDocument doc;
  engine::preset::PresetValidationReport rep;
  if (!trimmed.isEmpty() &&
      !m_presetManager.isFactoryPreset(
          engine::preset::PresetCategories::ListeningCorrection, trimmed) &&
      m_presetManager.loadDspPreset(engine::preset::DspPresetKind::PerDsp,
                                    engine::preset::DspPresetTarget::Peq,
                                    trimmed, doc, rep) &&
      applyPerDspPreset(QStringLiteral("peq"), trimmed)) {
    return;
  }

  QJsonObject det;
  det.insert(QStringLiteral("preset_id"), presetName);
  det.insert(QStringLiteral("category"), QStringLiteral("peq"));
  det.insert(QStringLiteral("stage"), QStringLiteral("preset_load"));
  log::LogService::instance().log(
      "DSP", "ApplyPEQPreset", "Failed",
      QString("Mastering PEQ preset '%1' not found (Listening Correction "
              "presets cannot be applied to Mastering Chain PEQ).")
          .arg(presetName),
      "DSPNode", presetName,
      QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
      QString(), QString(), log::ErrorCode::PresetNotFound, 0.0);
}

void EngineController::setFilterParams(double hpfFreq, bool hpfOn, int hpfSlope,
                                       double lpfFreq, bool lpfOn, int lpfSlope,
                                       double hpfQ, double lpfQ) {
  const double clampedHpfQ = std::clamp(hpfQ, 0.1, 10.0);
  const double clampedLpfQ = std::clamp(lpfQ, 0.1, 10.0);
  const auto parsedHpfSlope = HighLowPassFilter::slopeFromInt(hpfSlope);
  const auto parsedLpfSlope = HighLowPassFilter::slopeFromInt(lpfSlope);
  const uint8_t hpfSlopeCode = static_cast<uint8_t>(parsedHpfSlope);
  const uint8_t lpfSlopeCode = static_cast<uint8_t>(parsedLpfSlope);

  const bool paramEdited =
      std::abs(m_uiFilter.hpfFrequency() - std::clamp(hpfFreq, 10.0, 1000.0)) >
          1e-4 ||
      std::abs(m_uiFilter.lpfFrequency() -
               std::clamp(lpfFreq, 1000.0, 22000.0)) > 1e-4 ||
      m_uiFilter.hpfSlope() != parsedHpfSlope ||
      m_uiFilter.lpfSlope() != parsedLpfSlope ||
      std::abs(m_uiFilter.hpfQ() - clampedHpfQ) > 1e-4 ||
      std::abs(m_uiFilter.lpfQ() - clampedLpfQ) > 1e-4;
  const bool nodeEnableChanged = (m_uiFilter.isHpfEnabled() != hpfOn) ||
                                 (m_uiFilter.isLpfEnabled() != lpfOn);

  if (m_pipeline) {
    // P0-21: Continuous parameter update exclusively via lock-free
    // DspParameterMailbox
    m_pipeline->paramMailbox().setFilterParams(
        static_cast<float>(hpfFreq), static_cast<float>(lpfFreq), hpfSlopeCode,
        lpfSlopeCode, hpfOn, lpfOn, static_cast<float>(clampedHpfQ),
        static_cast<float>(clampedLpfQ));
  }
  m_uiFilter.setHpfFrequency(hpfFreq);
  m_uiFilter.setHpfEnabled(hpfOn);
  m_uiFilter.setHpfSlope(parsedHpfSlope);
  m_uiFilter.setHpfQ(clampedHpfQ);

  m_uiFilter.setLpfFrequency(lpfFreq);
  m_uiFilter.setLpfEnabled(lpfOn);
  m_uiFilter.setLpfSlope(parsedLpfSlope);
  m_uiFilter.setLpfQ(clampedLpfQ);

  if (!m_applyingDspPreset &&
      m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }

  if (paramEdited) {
    notifyManualDspParamChanged();
  } else if (nodeEnableChanged) {
    notifyDspNodeBypassChanged();
  }

  emit filterParametersChanged();
  emit diagnosticsChanged();
}

QVariantMap EngineController::getFilterParams() {
  QVariantMap map;
  map["hpfFrequency"] = m_uiFilter.hpfFrequency();
  map["hpfEnabled"] = m_uiFilter.isHpfEnabled();
  map["hpfSlope"] = static_cast<int>(m_uiFilter.hpfSlope());
  map["hpfSlopeDbOct"] =
      HighLowPassFilter::slopeToDbPerOct(m_uiFilter.hpfSlope());
  map["hpfQ"] = m_uiFilter.hpfQ();
  map["lpfFrequency"] = m_uiFilter.lpfFrequency();
  map["lpfEnabled"] = m_uiFilter.isLpfEnabled();
  map["lpfSlope"] = static_cast<int>(m_uiFilter.lpfSlope());
  map["lpfSlopeDbOct"] =
      HighLowPassFilter::slopeToDbPerOct(m_uiFilter.lpfSlope());
  map["lpfQ"] = m_uiFilter.lpfQ();
  map["bypassed"] = m_filterBypassed.load(std::memory_order_relaxed);
  return map;
}

QVariantList EngineController::getFilterCurve(int numPoints) {
  QVariantList list;
  if (numPoints < 2)
    return list;

  std::vector<double> freqs(static_cast<size_t>(numPoints));
  for (int i = 0; i < numPoints; ++i) {
    freqs[static_cast<size_t>(i)] =
        20.0 *
        std::pow(20000.0 / 20.0, static_cast<double>(i) / (numPoints - 1));
  }

  std::vector<double> outDb;
  m_uiFilter.calculateResponseCurve(freqs, outDb);

  for (int i = 0; i < numPoints; ++i) {
    QVariantMap pt;
    pt["f"] = freqs[static_cast<size_t>(i)];
    pt["db"] = outDb[static_cast<size_t>(i)];
    list.append(pt);
  }
  return list;
}

void EngineController::setCompressorParams(double thresholdDb, double ratio,
                                           double attackMs, double releaseMs,
                                           double makeupDb, double kneeDb) {
  bool enabled = !m_compBypassed.load(std::memory_order_relaxed);
  double sRate = m_pipeline ? m_pipeline->graphSampleRate() : 48000.0;
  m_uiComp.configure(sRate, thresholdDb, ratio, attackMs, releaseMs, makeupDb,
                     kneeDb, enabled);
  if (!m_applyingDspPreset &&
      m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }
  notifyManualDspParamChanged();
  emit compressorParametersChanged();

  if (m_pipeline) {
    // P0-14, P0-21: Configure executed on Control Thread and published
    // lock-free via EpochReclaimer. Live pipeline uses AudioNode::isBypassed()
    // as the bypass gate so parameter changes while bypassed remain ready when
    // unbypassed.
    m_pipeline->updateCompressor(thresholdDb, ratio, attackMs, releaseMs,
                                 makeupDb, kneeDb, true);
  }
}

QVariantMap EngineController::getCompressorParams() {
  QVariantMap map;
  map["thresholdDb"] = m_uiComp.thresholdDb();
  map["ratio"] = m_uiComp.ratio();
  map["attackMs"] = m_uiComp.attackMs();
  map["releaseMs"] = m_uiComp.releaseMs();
  map["makeupGainDb"] = m_uiComp.makeupGainDb();
  map["kneeDb"] = m_uiComp.kneeDb();
  map["enabled"] = m_uiComp.isEnabled();
  map["bypassed"] = m_compBypassed.load(std::memory_order_relaxed);
  map["gainReductionDb"] =
      m_pipeline ? m_pipeline->compressorGainReductionDb() : 0.0;
  return map;
}

void EngineController::setLimiterParams(double ceilingDb, double releaseMs,
                                        double lookaheadMs) {
  bool enabled = !m_limiterBypassed.load(std::memory_order_relaxed);
  double sRate = m_pipeline ? m_pipeline->graphSampleRate() : 48000.0;
  m_uiLimiter.configure(sRate, ceilingDb, releaseMs, lookaheadMs, enabled);
  if (!m_applyingDspPreset &&
      m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }
  notifyManualDspParamChanged();
  emit limiterParametersChanged();

  if (m_pipeline) {
    // P0-14, P0-21: Configure and instance preparation executed on Control
    // Thread
    m_pipeline->updatePeakLimiter(ceilingDb, releaseMs, lookaheadMs, true);
  }
}

QVariantMap EngineController::getLimiterParams() {
  QVariantMap map;
  map["ceilingDb"] = m_uiLimiter.ceilingDb();
  map["releaseMs"] = m_uiLimiter.releaseMs();
  map["lookaheadMs"] = m_uiLimiter.lookaheadMs();
  map["latencyFrames"] = m_pipeline
                             ? m_pipeline->limiterLatencyFrames()
                             : static_cast<int>(m_uiLimiter.latencyFrames());
  map["enabled"] = m_uiLimiter.isEnabled();
  map["bypassed"] = m_limiterBypassed.load(std::memory_order_relaxed);
  map["gainReductionDb"] =
      m_pipeline ? m_pipeline->limiterGainReductionDb() : 0.0;
  return map;
}

void EngineController::setReverbParams(double roomSize, double damping,
                                       double wetLevel, double predelayMs,
                                       bool tailPreserving,
                                       double decaySeconds) {
  bool enabled = !m_reverbBypassed.load(std::memory_order_relaxed);
  double sRate = m_pipeline ? m_pipeline->graphSampleRate() : 48000.0;
  m_uiReverb.configure(sRate, roomSize, damping, wetLevel, predelayMs,
                       tailPreserving, enabled, decaySeconds);
  if (!m_applyingDspPreset &&
      m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }
  notifyManualDspParamChanged();
  emit reverbParametersChanged();

  if (m_pipeline) {
    // P0-14, P0-21: Configure and instance preparation executed on Control
    // Thread (§5.6 tail retention & processing time budget limits)
    m_pipeline->updateReverb(
        roomSize, damping, wetLevel, predelayMs, tailPreserving, true,
        m_reverbMaxTailRetentionSeconds.load(std::memory_order_relaxed),
        m_reverbMaxProcessingTimeMs.load(std::memory_order_relaxed),
        decaySeconds);
  }
}

void EngineController::setReverbLimits(double maxTailRetentionSeconds,
                                       double maxProcessingTimeMs) {
  const double clampedRetention =
      std::clamp(maxTailRetentionSeconds, 0.1, 30.0);
  const double clampedBudgetMs = std::max(0.0, maxProcessingTimeMs);
  m_reverbMaxTailRetentionSeconds.store(clampedRetention,
                                        std::memory_order_relaxed);
  m_reverbMaxProcessingTimeMs.store(clampedBudgetMs, std::memory_order_relaxed);
  if (m_pipeline) {
    m_pipeline->updateReverb(
        m_uiReverb.roomSize(), m_uiReverb.damping(), m_uiReverb.wetLevel(),
        m_uiReverb.predelayMs(), m_uiReverb.isTailPreserving(), true,
        clampedRetention, clampedBudgetMs,
        m_uiReverb.usesExplicitDecay() ? m_uiReverb.decaySeconds() : -1.0);
  }
  if (SettingsManager::instance().isLoaded() && !m_applyingInitialSettings) {
    SettingsManager::instance().setReverbMaxTailSeconds(clampedRetention);
    SettingsManager::instance().setReverbMaxProcessingMs(clampedBudgetMs);
  }
  emit reverbParametersChanged();
}

QVariantMap EngineController::getReverbParams() {
  QVariantMap map;
  map["roomSize"] = m_uiReverb.roomSize();
  map["damping"] = m_uiReverb.damping();
  map["decaySeconds"] = m_uiReverb.decaySeconds();
  map["wetLevel"] = m_uiReverb.wetLevel();
  map["predelayMs"] = m_uiReverb.predelayMs();
  map["tailPreserving"] = m_uiReverb.isTailPreserving();
  map["enabled"] = m_uiReverb.isEnabled();
  map["bypassed"] = m_reverbBypassed.load(std::memory_order_relaxed);
  map["maxTailRetentionSeconds"] =
      m_reverbMaxTailRetentionSeconds.load(std::memory_order_relaxed);
  map["maxProcessingTimeMs"] =
      m_reverbMaxProcessingTimeMs.load(std::memory_order_relaxed);
  uint64_t budgetExceeded = 0;
  uint64_t tailTimeouts = 0;
  bool tailPreserveBypass = false;
  if (m_pipeline) {
    if (auto mc = m_pipeline->cloneMasterChainForVerification()) {
      for (size_t i = 0; i < mc->nodeCount(); ++i) {
        if (auto *rev =
                dynamic_cast<engine::pipeline::ReverbNode *>(mc->node(i))) {
          budgetExceeded = rev->processingBudgetExceededCount();
          tailTimeouts = rev->tailRetentionTimeoutRetireCount();
          tailPreserveBypass = rev->bypassBehavior() ==
                               engine::pipeline::BypassBehavior::TailPreserving;
          break;
        }
      }
    }
  }
  map["tailPreservingBypassActive"] = tailPreserveBypass;
  map["processingBudgetExceededCount"] =
      static_cast<qulonglong>(budgetExceeded);
  map["tailRetentionTimeoutRetireCount"] =
      static_cast<qulonglong>(tailTimeouts);
  return map;
}

QVariantMap EngineController::getLastPresetImportReport() const {
  std::lock_guard<std::mutex> lock(m_presetReportMutex);
  return m_lastPresetImportReport;
}

int EngineController::resolveDspTrimIndex(const QString &dspName) noexcept {
  const QString key = dspName.trimmed().toLower();
  if (key == QLatin1String("peq") || key == QLatin1String("masterpeq") ||
      key == QLatin1String("master peq")) {
    return static_cast<int>(engine::dsp::DspTrimTarget::Peq);
  }
  if (key == QLatin1String("geq") || key == QLatin1String("graphiceq") ||
      key == QLatin1String("graphic eq")) {
    return static_cast<int>(engine::dsp::DspTrimTarget::Geq);
  }
  if (key == QLatin1String("hpf")) {
    return static_cast<int>(engine::dsp::DspTrimTarget::Hpf);
  }
  if (key == QLatin1String("lpf")) {
    return static_cast<int>(engine::dsp::DspTrimTarget::Lpf);
  }
  if (key == QLatin1String("compressor") || key == QLatin1String("comp")) {
    return static_cast<int>(engine::dsp::DspTrimTarget::Compressor);
  }
  if (key == QLatin1String("limiter") || key == QLatin1String("peaklimiter") ||
      key == QLatin1String("peak limiter")) {
    return static_cast<int>(engine::dsp::DspTrimTarget::Limiter);
  }
  if (key == QLatin1String("reverb")) {
    return static_cast<int>(engine::dsp::DspTrimTarget::Reverb);
  }
  return -1;
}

bool EngineController::areAllDspTrimsZero() const noexcept {
  for (size_t i = 0; i < 7; ++i) {
    if (std::abs(m_dspInputTrimDb[i].load(std::memory_order_relaxed)) > 1e-4 ||
        std::abs(m_dspOutputTrimDb[i].load(std::memory_order_relaxed)) > 1e-4) {
      return false;
    }
  }
  return true;
}

void EngineController::setDspTrim(const QString &dspName, bool isOutput,
                                  double gainDb) {
  const int idx = resolveDspTrimIndex(dspName);
  if (idx < 0 || idx >= 7)
    return;

  double clamped = std::clamp(gainDb, -12.0, 12.0);
  if (std::abs(clamped) < 1e-6) {
    clamped = 0.0;
  }

  const size_t uIdx = static_cast<size_t>(idx);
  if (isOutput) {
    m_dspOutputTrimDb[uIdx].store(clamped, std::memory_order_relaxed);
  } else {
    m_dspInputTrimDb[uIdx].store(clamped, std::memory_order_relaxed);
  }

  if (uIdx == static_cast<size_t>(engine::dsp::DspTrimTarget::Hpf)) {
    m_uiFilter.setHpfTrimDb(
        m_dspInputTrimDb[uIdx].load(std::memory_order_relaxed),
        m_dspOutputTrimDb[uIdx].load(std::memory_order_relaxed), 0);
  } else if (uIdx == static_cast<size_t>(engine::dsp::DspTrimTarget::Lpf)) {
    m_uiFilter.setLpfTrimDb(
        m_dspInputTrimDb[uIdx].load(std::memory_order_relaxed),
        m_dspOutputTrimDb[uIdx].load(std::memory_order_relaxed), 0);
  }

  if (m_pipeline) {
    m_pipeline->paramMailbox().setDspTrim(uIdx, isOutput,
                                          static_cast<float>(clamped));
    m_pipeline->invalidateLevel1Measurement();
  }
  if (m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }

  emit dspTrimsChanged();
  emit diagnosticsChanged();
}

double EngineController::getDspTrim(const QString &dspName,
                                    bool isOutput) const {
  const int idx = resolveDspTrimIndex(dspName);
  if (idx < 0 || idx >= 7)
    return 0.0;
  const size_t uIdx = static_cast<size_t>(idx);
  return isOutput ? m_dspOutputTrimDb[uIdx].load(std::memory_order_relaxed)
                  : m_dspInputTrimDb[uIdx].load(std::memory_order_relaxed);
}

QVariantMap EngineController::getAllDspTrims() const {
  static constexpr const char *kNames[7] = {
      "PEQ", "GEQ", "HPF", "LPF", "Compressor", "Limiter", "Reverb"};
  QVariantMap out;
  for (size_t i = 0; i < 7; ++i) {
    QVariantMap entry;
    entry[QStringLiteral("inputDb")] =
        m_dspInputTrimDb[i].load(std::memory_order_relaxed);
    entry[QStringLiteral("outputDb")] =
        m_dspOutputTrimDb[i].load(std::memory_order_relaxed);
    out[QString::fromLatin1(kNames[i])] = entry;
  }
  return out;
}

void EngineController::resetAllDspTrims() {
  for (size_t i = 0; i < 7; ++i) {
    m_dspInputTrimDb[i].store(0.0, std::memory_order_relaxed);
    m_dspOutputTrimDb[i].store(0.0, std::memory_order_relaxed);
  }
  m_uiFilter.setHpfTrimDb(0.0, 0.0, 0);
  m_uiFilter.setLpfTrimDb(0.0, 0.0, 0);
  if (m_pipeline) {
    m_pipeline->paramMailbox().resetAllDspTrims();
    m_pipeline->invalidateLevel1Measurement();
  }
  if (m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }
  emit dspTrimsChanged();
  emit diagnosticsChanged();
}

QVariantList EngineController::getAudioNodeContracts() const {
  QVariantList out;
  auto appendChain =
      [&](const std::unique_ptr<engine::pipeline::AudioChain> &ch,
          const QString &chainLabel) {
        if (!ch)
          return;
        for (size_t i = 0; i < ch->nodeCount(); ++i) {
          const auto *n = ch->node(i);
          if (!n)
            continue;
          const auto c = n->contract();
          QVariantMap m;
          m["chain"] = chainLabel;
          m["name"] = QString::fromStdString(c.name);
          switch (c.affiliation) {
          case engine::pipeline::NodeAffiliation::RenderCommon:
            m["affiliation"] = QStringLiteral("RenderCommon");
            break;
          case engine::pipeline::NodeAffiliation::ListeningCorrection:
            m["affiliation"] = QStringLiteral("ListeningCorrection");
            break;
          case engine::pipeline::NodeAffiliation::RenderMonitorOnly:
            m["affiliation"] = QStringLiteral("RenderMonitorOnly");
            break;
          }
          m["inputChannels"] = static_cast<int>(c.inputChannels);
          m["outputChannels"] = static_cast<int>(c.outputChannels);
          m["sampleFormat"] = QStringLiteral("Float64Planar");
          m["maxBlockSize"] = static_cast<int>(c.maxBlockSize);
          m["sampleRate"] = c.sampleRate;
          m["latencyFrames"] =
              QVariant::fromValue(static_cast<qint64>(c.latencyFrames));
          switch (c.state) {
          case engine::pipeline::NodeState::Uninitialized:
            m["state"] = QStringLiteral("Uninitialized");
            break;
          case engine::pipeline::NodeState::Active:
            m["state"] = QStringLiteral("Active");
            break;
          case engine::pipeline::NodeState::Bypassed:
            m["state"] = QStringLiteral("Bypassed");
            break;
          case engine::pipeline::NodeState::TailRingout:
            m["state"] = QStringLiteral("TailRingout");
            break;
          case engine::pipeline::NodeState::Error:
            m["state"] = QStringLiteral("Error");
            break;
          }
          m["bypassBehavior"] =
              (c.bypassBehavior ==
               engine::pipeline::BypassBehavior::TailPreserving)
                  ? QStringLiteral("TailPreserving")
                  : QStringLiteral("Immediate");
          out.append(m);
        }
      };

  if (m_pipeline) {
    appendChain(m_pipeline->cloneMasterChainForVerification(),
                QStringLiteral("Master"));
    appendChain(m_pipeline->cloneListeningChainForVerification(),
                QStringLiteral("Listening"));
  }
  return out;
}

QStringList EngineController::availableListeningPresets() {
  return m_presetManager.listPresets(
      engine::preset::PresetCategories::ListeningCorrection);
}

QVariantList EngineController::listListeningPresets() const {
  QVariantList out;
  const QStringList names = m_presetManager.listPresets(
      engine::preset::PresetCategories::ListeningCorrection);
  for (const QString &name : names) {
    QVariantMap m;
    m[QStringLiteral("id")] = name;
    m[QStringLiteral("name")] = name;
    m[QStringLiteral("isFactory")] = m_presetManager.isFactoryPreset(
        engine::preset::PresetCategories::ListeningCorrection, name);
    out.append(m);
  }
  return out;
}

bool EngineController::setListeningPreset(const QString &presetName) {
  const QString trimmed = presetName.trimmed();
  auto failPreset = [&](const QString &errMsg, int32_t errCode) -> bool {
    engine::preset::PresetValidationReport rep;
    rep.ok = false;
    rep.errorMessage = errMsg;
    {
      std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
      m_lastDspPresetReport = rep;
    }
    QJsonObject det;
    det.insert(QStringLiteral("preset_id"), presetName);
    det.insert(QStringLiteral("category"),
               QString::fromLatin1(
                   engine::preset::PresetCategories::ListeningCorrection));
    det.insert(QStringLiteral("stage"), QStringLiteral("preset_load"));
    log::LogService::instance().log(
        "ListeningCorrection", "ApplyPreset", "Failed", errMsg,
        engine::preset::PresetCategories::ListeningCorrection, presetName,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
        QString(), QString(), errCode, 0.0);
    // Re-notify UI controls so selectors resync to the true active preset
    emit listeningPresetChanged(m_listeningPresetName);
    return false;
  };

  if (trimmed.isEmpty()) {
    return failPreset(QStringLiteral("Listening Correction preset name is empty."),
                      log::ErrorCode::PresetNotFound);
  }

  if (m_presetManager.isFactoryPreset(
          engine::preset::PresetCategories::ListeningCorrection, trimmed)) {
    if (m_pipeline) {
      // P0-27: Precompute preset coefficients on Control Thread and publish
      // atomically via Mailbox
      m_pipeline->paramMailbox().setListeningPreset(trimmed.toStdString());
      m_pipeline->invalidateLevel1Measurement();
    }
    const bool ok = m_uiListeningCorrection.applyPreset(trimmed.toStdString());
    if (!ok) {
      return failPreset(
          QStringLiteral("Failed to apply factory Listening Correction preset '%1'.")
              .arg(trimmed),
          log::ErrorCode::PresetParseFailed);
    }
    m_uiListeningCorrection.setPreampDb(0.0);
    m_listeningPresetName = trimmed;
    {
      std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
      m_lastDspPresetReport = engine::preset::PresetValidationReport{};
    }
    if (SettingsManager::instance().isLoaded() && !m_applyingInitialSettings) {
      SettingsManager::instance().setListeningPreset(trimmed);
    }
    emit listeningPresetChanged(m_listeningPresetName);
    emit peqParametersChanged();
    emit diagnosticsChanged();
    log::LogService::instance().log(
        "ListeningCorrection", "ApplyPreset", "Success",
        "Applied Listening Correction preset: " + trimmed, "Preset", trimmed);
    return true;
  }

  const QJsonObject obj = m_presetManager.loadPreset(
      engine::preset::PresetCategories::ListeningCorrection, trimmed);
  if (obj.isEmpty()) {
    return failPreset(
        QStringLiteral("Listening Correction preset '%1' not found.").arg(trimmed),
        log::ErrorCode::PresetNotFound);
  }
  if (!obj.contains("left_bands") && !obj.contains("right_bands") &&
      !obj.contains("bands")) {
    return failPreset(
        QStringLiteral("Listening Correction preset '%1' is missing band data.")
            .arg(trimmed),
        log::ErrorCode::PresetParseFailed);
  }

  const QString resolvedName =
      obj.value(QStringLiteral("name")).toString().trimmed().isEmpty()
          ? trimmed
          : obj.value(QStringLiteral("name")).toString().trimmed();
  if (!applyListeningCorrectionJson(obj, resolvedName)) {
    return failPreset(
        QStringLiteral("Failed to apply user Listening Correction preset '%1'.")
            .arg(resolvedName),
        log::ErrorCode::PresetParseFailed);
  }
  {
    std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
    m_lastDspPresetReport = engine::preset::PresetValidationReport{};
  }
  if (SettingsManager::instance().isLoaded() && !m_applyingInitialSettings) {
    SettingsManager::instance().setListeningPreset(m_listeningPresetName);
  }
  log::LogService::instance().log(
      "ListeningCorrection", "ApplyPreset", "Success",
      "Applied user Listening Correction preset: " + m_listeningPresetName,
      "Preset", m_listeningPresetName);
  return true;
}

bool EngineController::saveListeningPreset(const QString &name, bool overwrite) {
  const QString trimmed = name.trimmed();
  auto failSave = [&](const QString &errMsg) -> bool {
    engine::preset::PresetValidationReport rep;
    rep.ok = false;
    rep.errorMessage = errMsg;
    {
      std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
      m_lastDspPresetReport = rep;
    }
    log::LogService::instance().log(
        "PresetManagement", "SavePreset", "Failed",
        QString("Failed to save Listening Correction preset '%1': %2")
            .arg(trimmed, errMsg),
        engine::preset::PresetCategories::ListeningCorrection, trimmed);
    return false;
  };

  if (trimmed.isEmpty()) {
    return failSave(QStringLiteral("Preset name cannot be empty."));
  }
  if (m_presetManager.isFactoryPreset(
          engine::preset::PresetCategories::ListeningCorrection, trimmed)) {
    return failSave(
        QStringLiteral("Cannot overwrite read-only built-in preset '%1'.")
            .arg(trimmed));
  }
  if (!overwrite &&
      m_presetManager.hasUserPreset(
          engine::preset::PresetCategories::ListeningCorrection, trimmed)) {
    return failSave(
        QStringLiteral("Listening Correction preset '%1' already exists.")
            .arg(trimmed));
  }

  QJsonObject json = QJsonObject::fromVariantMap(captureCurrentStateAsPreset(
      engine::preset::PresetCategories::ListeningCorrection));
  json[QStringLiteral("preset_name")] = trimmed;
  if (!m_presetManager.savePreset(
          engine::preset::PresetCategories::ListeningCorrection, trimmed, json,
          overwrite)) {
    return failSave(
        QStringLiteral("Could not save Listening Correction preset '%1'.")
            .arg(trimmed));
  }

  const QJsonObject savedObj = m_presetManager.loadPreset(
      engine::preset::PresetCategories::ListeningCorrection, trimmed);
  const QString savedName =
      savedObj.value(QStringLiteral("name")).toString().trimmed().isEmpty()
          ? trimmed
          : savedObj.value(QStringLiteral("name")).toString().trimmed();

  {
    std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
    m_lastDspPresetReport = engine::preset::PresetValidationReport{};
  }
  m_listeningPresetName = savedName;
  if (SettingsManager::instance().isLoaded() && !m_applyingInitialSettings) {
    SettingsManager::instance().setListeningPreset(savedName);
  }
  log::LogService::instance().log(
      "PresetManagement", "SavePreset", "Success",
      QString("Saved Listening Correction preset '%1'.").arg(savedName),
      engine::preset::PresetCategories::ListeningCorrection, savedName);
  emit listeningPresetChanged(m_listeningPresetName);
  emit presetManagementChanged();
  return true;
}

QVariantMap EngineController::getListeningBand(bool isRightChannel,
                                               int bandIndex) {
  QVariantMap map;
  if (bandIndex < 0 ||
      bandIndex >= static_cast<int>(ParametricEQ::BANDS_PER_CHANNEL))
    return map;

  const auto &band =
      isRightChannel
          ? m_uiListeningCorrection.rightBand(static_cast<size_t>(bandIndex))
          : m_uiListeningCorrection.leftBand(static_cast<size_t>(bandIndex));
  map["index"] = bandIndex;
  map["channel"] = isRightChannel ? "Right" : "Left";
  map["enabled"] = band.enabled;
  map["type"] = static_cast<int>(band.type);
  map["frequency"] = band.frequency;
  map["gainDb"] = band.gainDb;
  map["q"] = band.Q;
  return map;
}

void EngineController::setListeningBand(bool isRightChannel, int bandIndex,
                                        double frequency, double gainDb,
                                        double q, int filterType,
                                        bool enabled) {
  if (bandIndex < 0 ||
      bandIndex >= static_cast<int>(ParametricEQ::BANDS_PER_CHANNEL))
    return;

  ParametricEQ::BandConfig cfg;
  cfg.frequency = frequency;
  cfg.gainDb = gainDb;
  cfg.Q = q;
  cfg.type = static_cast<BiquadFilterType>(std::clamp(filterType, 0, 5));
  cfg.enabled = enabled;

  if (m_pipeline) {
    m_pipeline->paramMailbox().setListeningBand(
        isRightChannel, static_cast<size_t>(bandIndex), cfg);
  }
  if (isRightChannel) {
    m_uiListeningCorrection.setRightBand(static_cast<size_t>(bandIndex), cfg);
  } else {
    m_uiListeningCorrection.setLeftBand(static_cast<size_t>(bandIndex), cfg);
  }
  m_listeningPresetName = QStringLiteral("Custom");
  emit listeningPresetChanged(m_listeningPresetName);
  emit diagnosticsChanged();
}

QVariantList EngineController::getListeningCurve(bool isRightChannel,
                                                 int numPoints) {
  QVariantList list;
  if (numPoints < 2)
    return list;

  std::vector<double> freqs(static_cast<size_t>(numPoints));
  for (int i = 0; i < numPoints; ++i) {
    freqs[static_cast<size_t>(i)] =
        20.0 *
        std::pow(20000.0 / 20.0, static_cast<double>(i) / (numPoints - 1));
  }

  std::vector<double> leftDb, rightDb;
  m_uiListeningCorrection.calculateCompositeResponse(freqs, leftDb, rightDb,
                                                     true, true);
  const auto &target = isRightChannel ? rightDb : leftDb;
  for (int i = 0; i < numPoints; ++i) {
    QVariantMap pt;
    pt["f"] = freqs[static_cast<size_t>(i)];
    pt["db"] = target[static_cast<size_t>(i)];
    list.append(pt);
  }
  return list;
}

bool EngineController::findDspNode(const QString &nodeName, uint8_t &outChain,
                                   uint8_t &outIndex) const noexcept {
  auto idxOrInvalid = [&](size_t canonicalSlot) -> bool {
    const uint8_t idx =
        m_masterNodeIndices[canonicalSlot].load(std::memory_order_relaxed);
    if (idx == 0xFF)
      return false;
    outChain = 0;
    outIndex = idx;
    return true;
  };
  if (nodeName == "PEQ")
    return idxOrInvalid(0);
  if (nodeName == "GEQ")
    return idxOrInvalid(1);
  if (nodeName == "Filter")
    return idxOrInvalid(2);
  if (nodeName == "Compressor")
    return idxOrInvalid(3);
  if (nodeName == "ExternalInsert" || nodeName == "Insert")
    return idxOrInvalid(4);
  if (nodeName == "Reverb")
    return idxOrInvalid(5);
  if (nodeName == "Limiter")
    return idxOrInvalid(6);
  if (nodeName == "ListeningCorrection") {
    outChain = 1;
    outIndex = 0;
    return true;
  }
  return false;
}

void EngineController::emitDspNodeSignal(const QString &nodeName) {
  if (nodeName == "PEQ")
    emit peqParametersChanged();
  else if (nodeName == "GEQ")
    emit geqParametersChanged();
  else if (nodeName == "Filter")
    emit filterParametersChanged();
  else if (nodeName == "Compressor")
    emit compressorParametersChanged();
  else if (nodeName == "ExternalInsert" || nodeName == "Insert")
    emit externalInsertStatusChanged();
  else if (nodeName == "Reverb")
    emit reverbParametersChanged();
  else if (nodeName == "Limiter")
    emit limiterParametersChanged();
  else if (nodeName == "ListeningCorrection")
    emit outputRoutingModeChanged(
        m_outputRoutingMode.load(std::memory_order_relaxed));
}

void EngineController::setDspNodeBypass(const QString &nodeName, bool bypass) {
  uint8_t targetChain = 0;
  uint8_t nodeIndex = 0;
  if (!findDspNode(nodeName, targetChain, nodeIndex)) {
    return;
  }

  const bool prevBypassed = isDspNodeBypassed(nodeName);
  if (prevBypassed == bypass) {
    return;
  }

  const bool effectiveBypass =
      (nodeName == "GEQ")
          ? (bypass || m_geqGlobalBypass.load(std::memory_order_relaxed))
          : ((nodeName == "PEQ")
                 ? (bypass || m_peqGlobalBypass.load(std::memory_order_relaxed))
                 : bypass);

  if (m_pipeline) {
    engine::dsp::DspCommand cmd;
    cmd.type = engine::dsp::DspCommandType::SetNodeBypass;
    cmd.index = nodeIndex;
    cmd.subIndex = targetChain;
    cmd.boolFlag1 = effectiveBypass ? 1 : 0;
    if (!m_pipeline->paramQueue().push(cmd)) {
      log::LogService::instance().log(
          "DSP", "NodeBypass", "Failed",
          QString(
              "Failed to set bypass for %1: parameter queue full (code: 3001)")
              .arg(nodeName),
          "DSPNode", nodeName);
      emit dspQueueOverflowWarning(static_cast<int>(cmd.type));
      // Ensure UI stays synchronized with actual DSP state on failure (P1-2)
      emitDspNodeSignal(nodeName);
      return;
    }
  }

  // Command successfully queued into Audio Thread: update state (P1-2)
  // Parameter values are strictly PRESERVED and not erased or reset on bypass
  bool isChainNode = false;
  if (nodeName == "PEQ") {
    m_peqBypassed.store(bypass, std::memory_order_relaxed);
    m_uiPeq.setEnabled(!effectiveBypass);
    isChainNode = true;
  } else if (nodeName == "GEQ") {
    m_geqBypassed.store(bypass, std::memory_order_relaxed);
    m_uiGeq.setEnabled(!effectiveBypass);
    isChainNode = true;
  } else if (nodeName == "Filter") {
    m_filterBypassed.store(bypass, std::memory_order_relaxed);
    isChainNode = true;
  } else if (nodeName == "Compressor") {
    m_compBypassed.store(bypass, std::memory_order_relaxed);
    m_uiComp.setEnabled(!bypass);
    isChainNode = true;
  } else if (nodeName == "ExternalInsert" || nodeName == "Insert") {
    m_insertBypassed.store(bypass, std::memory_order_relaxed);
    if (m_insertNode) {
      if (m_pipeline) {
        m_insertNode->setLocalBypassOnly(bypass);
      } else {
        m_insertNode->setBypassed(bypass);
      }
    }
  } else if (nodeName == "Reverb") {
    m_reverbBypassed.store(bypass, std::memory_order_relaxed);
    m_uiReverb.setEnabled(!bypass);
    isChainNode = true;
  } else if (nodeName == "Limiter") {
    m_limiterBypassed.store(bypass, std::memory_order_relaxed);
    m_uiLimiter.setEnabled(!bypass);
    isChainNode = true;
  } else if (nodeName == "ListeningCorrection") {
    m_listeningCorrectionBypassed.store(bypass, std::memory_order_relaxed);
  }

  if (isChainNode) {
    notifyDspNodeBypassChanged();
  }
  if ((isChainNode || nodeName == "ExternalInsert" || nodeName == "Insert") &&
      !m_applyingDspPreset &&
      m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }
  emitDspNodeSignal(nodeName);
  emit diagnosticsChanged();
  log::LogService::instance().log(
      "DSP", "NodeBypass", "Success",
      QString("%1 Bypass %2").arg(nodeName, bypass ? "Engaged" : "Disengaged"),
      "DSPNode", nodeName);
}

bool EngineController::resyncDspNodeBypass(const QString &nodeName) {
  if (!m_pipeline)
    return false;
  uint8_t targetChain = 0;
  uint8_t nodeIndex = 0;
  if (!findDspNode(nodeName, targetChain, nodeIndex)) {
    return false;
  }

  const bool rawState = isDspNodeBypassed(nodeName);
  const bool state =
      (nodeName == "GEQ")
          ? (rawState || m_geqGlobalBypass.load(std::memory_order_relaxed))
          : ((nodeName == "PEQ") ? (rawState || m_peqGlobalBypass.load(
                                                    std::memory_order_relaxed))
                                 : rawState);
  engine::dsp::DspCommand cmd;
  cmd.type = engine::dsp::DspCommandType::SetNodeBypass;
  cmd.index = nodeIndex;
  cmd.subIndex = targetChain;
  cmd.boolFlag1 = state ? 1 : 0;

  if (m_pipeline->paramQueue().push(cmd)) {
    log::LogService::instance().log(
        "DSP", "NodeBypassResync", "Success",
        QString("%1 bypass resynchronized to %2")
            .arg(nodeName, state ? "true" : "false"),
        "DSPNode", nodeName);
    emitDspNodeSignal(nodeName);
    return true;
  }

  log::LogService::instance().log(
      "DSP", "NodeBypassResync", "Failed",
      QString("Failed to resynchronize bypass for %1: queue full (code: 3006)")
          .arg(nodeName),
      "DSPNode", nodeName);
  return false;
}

bool EngineController::isDspNodeBypassed(const QString &nodeName) {
  if (nodeName == "PEQ")
    return m_peqBypassed.load(std::memory_order_relaxed);
  if (nodeName == "GEQ")
    return m_geqBypassed.load(std::memory_order_relaxed);
  if (nodeName == "Filter")
    return m_filterBypassed.load(std::memory_order_relaxed);
  if (nodeName == "Compressor")
    return m_compBypassed.load(std::memory_order_relaxed);
  if (nodeName == "ExternalInsert" || nodeName == "Insert")
    return m_insertBypassed.load(std::memory_order_relaxed);
  if (nodeName == "Limiter")
    return m_limiterBypassed.load(std::memory_order_relaxed);
  if (nodeName == "Reverb")
    return m_reverbBypassed.load(std::memory_order_relaxed);
  if (nodeName == "ListeningCorrection")
    return m_listeningCorrectionBypassed.load(std::memory_order_relaxed);
  return false;
}

bool EngineController::isDspNodeAppliedBypassed(
    const QString &nodeName) const noexcept {
  if (!m_pipeline)
    return false;
  uint8_t targetChain = 0;
  uint8_t nodeIndex = 0;
  if (!findDspNode(nodeName, targetChain, nodeIndex)) {
    return false;
  }
  if (targetChain == 1) {
    return m_pipeline->isListeningNodeBypassed(nodeIndex);
  }
  return m_pipeline->isMasterNodeBypassed(nodeIndex);
}

void EngineController::renderOfflineBlock(float *outInterleaved,
                                          size_t frames) {
  if (m_audioOutput) {
    m_audioOutput->renderOfflineBlock(outInterleaved, frames);
  }
}

void EngineController::renderOfflineRawBlock(void *outInterleaved,
                                             size_t frames) {
  if (m_audioOutput) {
    m_audioOutput->renderOfflineRawBlock(outInterleaved, frames);
  }
}

QVariantMap EngineController::getDeckState(const QString &deckId) {
  QVariantMap map;
  if (!m_deckManager || deckId.isEmpty())
    return map;
  char id = deckId.toUpper().at(0).toLatin1();
  auto *d = m_deckManager->deck(id);
  if (!d)
    return map;

  if (d->checkAndResetTrackChanged()) {
    if (m_waveformExtractor && !d->trackInfo().path.empty()) {
      m_waveformExtractor->requestWaveform(d->trackInfo().path);
    }
    if (const auto *ra = d->folderSession().readAheadTrack()) {
      if (m_waveformExtractor && !ra->path.empty()) {
        m_waveformExtractor->requestWaveform(ra->path);
      }
    }
    emit deckStateChanged(deckId);
  }

  map["id"] = QString(d->id());
  map["state"] = static_cast<int>(d->state());
  map["playing"] = (d->state() == engine::deck::TransportState::Playing);
  const auto playheadFrames = QVariant::fromValue(d->playhead());
  map["playhead"] = playheadFrames;
  map["positionFrames"] = playheadFrames;
  map["offsetFrames"] = QVariant::fromValue(d->offsetFrames());
  map["levelMatchDb"] = d->levelMatchGainDb();
  map["isLocked"] = d->isLocked();
  map["hasError"] = d->worker().hasDecodeError();
  const QString trackQPath = QString::fromStdString(d->trackInfo().path);
  map["path"] = trackQPath;
  map["fileName"] =
      trackQPath.isEmpty() ? QString() : QFileInfo(trackQPath).fileName();
  map["sampleRate"] = d->trackInfo().sampleRate;
  map["channels"] = d->trackInfo().channels;
  map["totalFrames"] = QVariant::fromValue(d->trackInfo().totalFrames);

  engine::audio::TrackLufsInfo lufsInfo;
  if (m_waveformExtractor && d->isOpen() && !d->trackInfo().path.empty()) {
    lufsInfo = m_waveformExtractor->queryTrackLufs(d->trackInfo().path);
    if (!lufsInfo.ready && !lufsInfo.measuring) {
      m_waveformExtractor->requestWaveform(d->trackInfo().path);
      lufsInfo.measuring = true;
    }
  }
  map["lufsReady"] = lufsInfo.ready;
  map["hasLufs"] = lufsInfo.hasLufs;
  map["lufsMeasuring"] = lufsInfo.measuring;
  map["integratedLufs"] = lufsInfo.lufs;

  auto meta = d->metadata();
  if (meta) {
    map["title"] = QString::fromStdString(meta->title);
    map["artist"] = QString::fromStdString(meta->artist);
    map["album"] = QString::fromStdString(meta->album);
    map["codec"] = QString::fromStdString(meta->codecName).toUpper();
    map["bitDepth"] = static_cast<int>(meta->bitDepth);
    map["durationSeconds"] = meta->durationSeconds;
  } else {
    map["title"] = "";
    map["artist"] = "";
    map["album"] = "";
    map["codec"] = "";
    map["bitDepth"] = 16;
    map["durationSeconds"] =
        (d->trackInfo().sampleRate > 0)
            ? (static_cast<double>(d->trackInfo().totalFrames) /
               d->trackInfo().sampleRate)
            : 0.0;
  }

  const auto &fs = d->folderSession();
  map["folderActive"] = fs.isActive();
  map["folderPath"] = QString::fromStdString(fs.folderPath());
  map["folderCurrentIndex"] = static_cast<int>(fs.currentIndex());
  map["folderTotalTracks"] = static_cast<int>(fs.totalTracks());

  const auto *ra = fs.readAheadTrack();
  map["readAheadFile"] = ra ? QString::fromStdString(ra->fileName) : QString();

  const auto &wsMgr = engine::workspace::WorkspaceManager::instance();
  const bool wsOpen = wsMgr.hasOpenWorkspace();
  const bool insideOpenWs = wsOpen && !trackQPath.isEmpty() &&
                            wsMgr.isPathInsideOpenWorkspace(trackQPath, false);
  const auto origin =
      trackQPath.isEmpty()
          ? engine::workspace::TrackOrigin::OutsideWorkspace
          : wsMgr.classifyTrackOrigin(trackQPath, meta ? meta.get() : nullptr);
  map["isInsideOpenWorkspace"] = insideOpenWs;
  map["canCopyToWorkspace"] = wsOpen && !trackQPath.isEmpty() && !insideOpenWs;
  map["trackOrigin"] = static_cast<int>(origin);

  return map;
}

// =========================================================================
// Phase 3: External Insert Host Operations (Section 6.0)
// =========================================================================

void EngineController::syncExternalInsertBypassToPipeline(bool bypass) {
  m_insertBypassed.store(bypass, std::memory_order_relaxed);
  bool queuedToPipeline = false;
  if (m_pipeline) {
    uint8_t chain = 0, idx = 0;
    if (findDspNode(QStringLiteral("ExternalInsert"), chain, idx)) {
      engine::dsp::DspCommand cmd;
      cmd.type = engine::dsp::DspCommandType::SetNodeBypass;
      cmd.subIndex = chain;
      cmd.index = idx;
      cmd.boolFlag1 = bypass ? 1 : 0;
      queuedToPipeline = m_pipeline->paramQueue().push(cmd);
    }
  }
  if (m_insertNode) {
    if (queuedToPipeline) {
      m_insertNode->setLocalBypassOnly(bypass);
    } else {
      m_insertNode->setBypassed(bypass);
    }
  }
}

QVariantList EngineController::discoverExternalInsertPorts() const {
  QVariantList out;
  const double sr = m_pipeline ? m_pipeline->graphSampleRate() : 48000.0;
  size_t bs = 256;
  if (m_audioOutput) {
    const auto diag = m_audioOutput->diagnostics();
    bs = (diag.negotiatedQuantum > 0)
             ? diag.negotiatedQuantum
             : (diag.bufferFrames > 0 ? diag.bufferFrames : 256);
  }

  std::vector<engine::insert::ExternalPortInfo> ports;
  if (m_insertTransport && !m_insertTransport->diagnostics().simulationMode) {
    if (m_activeAudioBackend == QStringLiteral("JACK")) {
      ports = engine::insert::JackInsertTransport::discoverHosts(sr, bs);
    } else {
      ports = engine::insert::PipeWireInsertTransport::discoverHosts(sr, bs);
    }
  }
  if (ports.empty() && m_activeAudioBackend != QStringLiteral("JACK")) {
    ports = engine::insert::ExternalInsertBridge::discoverPorts(sr, bs);
  }

  for (const auto &p : ports) {
    QVariantMap m;
    m["clientName"] = QString::fromStdString(p.clientName);
    m["sendPortL"] = QString::fromStdString(p.sendPortL);
    m["sendPortR"] = QString::fromStdString(p.sendPortR);
    m["returnPortL"] = QString::fromStdString(p.returnPortL);
    m["returnPortR"] = QString::fromStdString(p.returnPortR);
    m["sampleRate"] = p.sampleRate;
    m["bufferSize"] = static_cast<int>(p.bufferSize);
    m["reportedLatencyFrames"] = static_cast<int>(p.reportedLatencyFrames);
    m["latencyReported"] = p.latencyReported;
    out.append(m);
  }
  return out;
}

bool EngineController::configureExternalInsert(
    const QString &clientName, const QString &sendL, const QString &sendR,
    const QString &returnL, const QString &returnR, double sampleRate,
    int bufferSize, int reportedLatencyFrames) {
  return configureExternalInsertWithMetadata(
      clientName, sendL, sendR, returnL, returnR, sampleRate, bufferSize,
      reportedLatencyFrames, reportedLatencyFrames >= 0, QString(), QString(),
      QString());
}

bool EngineController::configureExternalInsertWithMetadata(
    const QString &clientName, const QString &sendL, const QString &sendR,
    const QString &returnL, const QString &returnR, double sampleRate,
    int bufferSize, int reportedLatencyFrames, bool latencyReported,
    const QString &pluginName, const QString &pluginUri,
    const QString &hostPresetReference) {
  if (!m_insertNode)
    return false;

  if (m_calActive) {
    finishHardwareCalibration(false, true);
  }

  const double engineRate =
      m_pipeline ? m_pipeline->graphSampleRate() : 48000.0;
  double sRate = (sampleRate > 0.0) ? sampleRate : engineRate;
  size_t activeQuantum = 256;
  if (m_audioOutput) {
    const auto diag = m_audioOutput->diagnostics();
    if (diag.negotiatedQuantum > 0) {
      activeQuantum = diag.negotiatedQuantum;
    } else if (diag.bufferFrames > 0) {
      activeQuantum = diag.bufferFrames;
    }
  }
  const size_t engineQuantum = activeQuantum;
  size_t bSize =
      (bufferSize > 0) ? static_cast<size_t>(bufferSize) : engineQuantum;

  engine::insert::ExternalPortInfo info{
      clientName.toStdString(),
      sendL.toStdString(),
      sendR.toStdString(),
      returnL.toStdString(),
      returnR.toStdString(),
      sRate,
      bSize,
      static_cast<uint32_t>(std::max(0, reportedLatencyFrames)),
      latencyReported,
      pluginName.toStdString(),
      pluginUri.toStdString(),
      hostPresetReference.toStdString()};

  bool ok = m_insertNode->bridge().configure(info, engineRate, engineQuantum);
  m_lastObservedTransportXRuns = 0;
  m_lastObservedReturnOverflows = 0;
  m_lastObservedInsertSendBlocks = 0;
  m_lastObservedInsertReturnCallbacks = 0;
  m_insertStallTicks = 0;
  m_insertXRunHoldTicks = 0;
  m_insertAnomalyLogCooldownTicks = 0;
  m_calLastError.clear();
  if (ok) {
    syncExternalInsertBypassToPipeline(false);
    const auto trDiag = m_insertNode->bridge().transportDiagnostics();
    QJsonObject det;
    det.insert(QStringLiteral("host_name"), clientName);
    det.insert(QStringLiteral("plugin_id"),
               pluginUri.isEmpty() ? QStringLiteral("external_jack_bridge")
                                   : pluginUri);
    det.insert(QStringLiteral("plugin_name"), pluginName);
    det.insert(QStringLiteral("host_preset_reference"), hostPresetReference);
    det.insert(QStringLiteral("sample_rate_hz"), sRate);
    det.insert(QStringLiteral("buffer_size"), static_cast<int>(bSize));
    det.insert(QStringLiteral("reported_latency_frames"),
               reportedLatencyFrames);
    det.insert(QStringLiteral("latency_reported"), latencyReported);
    det.insert(QStringLiteral("reported_latency_ms"),
               (sRate > 0.0) ? (reportedLatencyFrames * 1000.0 / sRate) : 0.0);
    det.insert(QStringLiteral("latency_source"),
               latencyReported ? QStringLiteral("host_reported")
                               : QStringLiteral("not_reported"));
    det.insert(QStringLiteral("transport_simulation_mode"),
               trDiag.simulationMode);
    det.insert(QStringLiteral("transport_active_links"),
               static_cast<int>(trDiag.activeLinksCreated));
    log::LogService::instance().log(
        "ExternalInsert", "Configure", "Success",
        QString("Connected external insert host '%1' [Send: %2/%3, Return: "
                "%4/%5, Links: %6, Mode: %7, Latency: %8]")
            .arg(clientName, sendL, sendR, returnL, returnR)
            .arg(trDiag.activeLinksCreated)
            .arg(trDiag.simulationMode
                     ? QStringLiteral("Simulation")
                     : (m_activeAudioBackend == QStringLiteral("JACK")
                            ? QStringLiteral("Live JACK")
                            : QStringLiteral("Live PipeWire")))
            .arg(latencyReported
                     ? (QString::number(reportedLatencyFrames) + " frames")
                     : QStringLiteral("Not Reported")),
        "InsertBridge", clientName,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)));
  } else {
    syncExternalInsertBypassToPipeline(true);
    QJsonObject det;
    det.insert(QStringLiteral("host_name"), clientName);
    det.insert(QStringLiteral("stage"), QStringLiteral("bridge_configure"));
    det.insert(QStringLiteral("error_detail"),
               QString::fromStdString(m_insertNode->bridge().lastError()));
    det.insert(QStringLiteral("host_sample_rate_hz"), sRate);
    det.insert(QStringLiteral("graph_sample_rate_hz"), engineRate);
    det.insert(QStringLiteral("host_buffer_size"), static_cast<qint64>(bSize));
    det.insert(QStringLiteral("graph_buffer_size"),
               static_cast<qint64>(engineQuantum));
    log::LogService::instance().log(
        "ExternalInsert", "Configure", "Failed",
        QString("Failed to configure external insert host '%1': %2")
            .arg(clientName,
                 QString::fromStdString(m_insertNode->bridge().lastError())),
        "InsertBridge", clientName,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
        QString(), QString(), log::ErrorCode::ExternalHostFailed, 0.0);
  }

  emit externalInsertStatusChanged();
  emit diagnosticsChanged();
  return ok;
}

void EngineController::setExternalInsertPosition(int positionIndex) {
  const int clamped = std::clamp(positionIndex, 0, 6);
  if (m_pipeline) {
    std::array<uint8_t, 7> newIndices{};
    if (m_pipeline->repositionExternalInsert(static_cast<size_t>(clamped),
                                             newIndices)) {
      for (size_t k = 0; k < 7; ++k) {
        m_masterNodeIndices[k].store(newIndices[k], std::memory_order_relaxed);
      }
      m_externalInsertPosition.store(clamped, std::memory_order_relaxed);
      if (SettingsManager::instance().isLoaded() &&
          !m_applyingInitialSettings) {
        SettingsManager::instance().setExternalInsertPosition(clamped);
      }
      emit externalInsertStatusChanged();
      emit diagnosticsChanged();
      log::LogService::instance().log(
          QStringLiteral("ExternalInsert"), QStringLiteral("Reposition"),
          QStringLiteral("Success"),
          QString("Repositioned External Insert to master slot %1")
              .arg(clamped),
          QStringLiteral("InsertBridge"), QStringLiteral("External Insert"));
    }
  }
}

int EngineController::externalInsertPosition() const noexcept {
  return m_externalInsertPosition.load(std::memory_order_relaxed);
}

void EngineController::setExternalInsertDisconnectPolicy(int policy) {
  if (!m_insertNode)
    return;
  const int clamped = std::clamp(policy, 0, 2);
  m_insertNode->bridge().setDisconnectPolicy(
      static_cast<engine::insert::DisconnectPolicy>(clamped));
  if (SettingsManager::instance().isLoaded() && !m_applyingInitialSettings) {
    SettingsManager::instance().setExternalInsertDisconnectPolicy(clamped);
  }
  emit externalInsertStatusChanged();
  emit diagnosticsChanged();
}

int EngineController::externalInsertDisconnectPolicy() const noexcept {
  if (!m_insertNode)
    return 0;
  return static_cast<int>(m_insertNode->bridge().disconnectPolicy());
}

void EngineController::setExternalInsertBypass(bool bypass) {
  if (!m_insertNode)
    return;
  syncExternalInsertBypassToPipeline(bypass);
  log::LogService::instance().log(
      "ExternalInsert", "SetBypass", "Success",
      bypass ? "External insert bypassed (Dry)."
             : "External insert active (Wet).",
      "InsertBridge",
      QString::fromStdString(m_insertNode->bridge().config().clientName));
  emit externalInsertStatusChanged();
  emit diagnosticsChanged();
}

void EngineController::triggerInsertLatencyMeasurement() {
  if (!m_insertNode)
    return;
  m_insertNode->bridge().triggerLatencyMeasurement();
  log::LogService::instance().log(
      "ExternalInsert", "MeasureLatency", "Success",
      "Triggered roundtrip impulse latency measurement.", "InsertBridge",
      QString::fromStdString(m_insertNode->bridge().config().clientName));
  emit externalInsertStatusChanged();
}

void EngineController::calibrateInsertLatency() {
  if (!m_insertNode)
    return;

  auto &bridge = m_insertNode->bridge();
  const auto st = bridge.state();
  if (m_directModeEnabled.load(std::memory_order_acquire)) {
    log::LogService::instance().log(
        QStringLiteral("ExternalInsert"), QStringLiteral("CalibrateLatency"),
        QStringLiteral("Failed"),
        QStringLiteral(
            "Cannot calibrate latency while Direct Mode is enabled."),
        QStringLiteral("InsertBridge"),
        QString::fromStdString(bridge.config().clientName));
    emit externalInsertStatusChanged();
    return;
  }
  if (!engine::insert::ExternalInsertBridge::isOperationalState(st) ||
      !bridge.isTransportLiveConnected()) {
    log::LogService::instance().log(
        QStringLiteral("ExternalInsert"), QStringLiteral("CalibrateLatency"),
        QStringLiteral("Failed"),
        QStringLiteral(
            "Cannot calibrate latency: external insert host is not connected."),
        QStringLiteral("InsertBridge"),
        QString::fromStdString(bridge.config().clientName),
        QStringLiteral("{}"), QString(), QString(),
        log::ErrorCode::ExternalHostFailed, 0.0);
    emit externalInsertStatusChanged();
    return;
  }

  if (m_calActive) {
    return;
  }

  m_calRestoreBypass = isExternalInsertBypassed();
  if (m_calRestoreBypass) {
    syncExternalInsertBypassToPipeline(false);
  }

  if (m_pipeline) {
    m_pipeline->setCalibrationMonitorMute(true);
  }
  m_calLastError.clear();
  bridge.beginLatencyCalibrationSession();
  m_calTargetProbes = 3;
  m_calCompletedProbes = 0;
  m_calActive = true;

  // In headless/offline simulation mode, PipeWireAudioOutput's real-time thread
  // is not running, so drive the isolated probe synchronously through
  // ExternalInsertBridge::process() -> PipeWireInsertTransport.
  if (m_audioOutput && m_audioOutput->isOfflineSimulationMode()) {
    bridge.setCalibrationHoldMute(true);
    const size_t blockFrames = std::max<size_t>(
        64, bridge.config().bufferSize > 0 ? bridge.config().bufferSize : 256);
    std::vector<double> bufL(blockFrames, 0.0);
    std::vector<double> bufR(blockFrames, 0.0);
    for (uint32_t p = 0; p < m_calTargetProbes; ++p) {
      bridge.startHardwareProbe(4096, 16384);
      int64_t frames = -1;
      double snrDb = 0.0;
      bool timedOut = false;
      for (int iter = 0; iter < 128; ++iter) {
        std::fill(bufL.begin(), bufL.end(), 0.0);
        std::fill(bufR.begin(), bufR.end(), 0.0);
        bridge.process(bufL.data(), bufR.data(), blockFrames);
        if (bridge.pollHardwareProbe(frames, snrDb, timedOut)) {
          break;
        }
      }
      if (!timedOut && frames >= 0) {
        recordInsertLatencyCalibrationSample(frames, snrDb);
      }
    }
    finishHardwareCalibration(m_calRestoreBypass, false);
    const auto cand = bridge.latencyCalibrationCandidate();
    log::LogService::instance().log(
        QStringLiteral("ExternalInsert"), QStringLiteral("CalibrateLatency"),
        cand.hasMeasurement ? QStringLiteral("Success")
                            : QStringLiteral("Failed"),
        QString::fromStdString(cand.summary), QStringLiteral("InsertBridge"),
        QString::fromStdString(bridge.config().clientName));
    emit externalInsertStatusChanged();
    return;
  }

  // Live PipeWire graph mode:
  // Step 1 (ticks 5..2 = 100ms): smoothly fade monitor output down via
  // AudioPipeline ParameterSmoother without abruptly chopping
  // ExternalInsertBridge audio. Step 2 (tick 1 = 25ms): engage holdMute to
  // flush silence through external host before Probe 0.
  m_calSettleTicks = 5;
  if (!m_calProbeTimer) {
    m_calProbeTimer = new QTimer(this);
    m_calProbeTimer->setInterval(25);
    connect(m_calProbeTimer, &QTimer::timeout, this,
            &EngineController::pollHardwareCalibrationProbe);
  }
  m_calProbeTimer->start();
  log::LogService::instance().log(
      QStringLiteral("ExternalInsert"), QStringLiteral("CalibrateLatency"),
      QStringLiteral("Info"),
      QStringLiteral("Started 3-sample live PipeWire hardware round-trip "
                     "latency calibration (monitor output muted)."),
      QStringLiteral("InsertBridge"),
      QString::fromStdString(bridge.config().clientName));
  emit externalInsertStatusChanged();
}

void EngineController::finishHardwareCalibration(bool restoreBypass,
                                                 bool cancelSession) {
  if (m_calProbeTimer) {
    m_calProbeTimer->stop();
  }
  m_calActive = false;
  m_calSettleTicks = 0;
  if (m_insertNode) {
    auto &bridge = m_insertNode->bridge();
    bridge.cancelHardwareProbe();
    bridge.setCalibrationHoldMute(false);
    if (cancelSession) {
      bridge.cancelLatencyCalibrationSession();
    }
    if (restoreBypass) {
      syncExternalInsertBypassToPipeline(true);
    }
  }
  if (m_pipeline) {
    m_pipeline->setCalibrationMonitorMute(false);
  }
}

void EngineController::pollHardwareCalibrationProbe() {
  if (!m_calActive || !m_insertNode) {
    finishHardwareCalibration(false, false);
    return;
  }

  auto &bridge = m_insertNode->bridge();
  if (m_calSettleTicks > 0) {
    --m_calSettleTicks;
    if (m_calSettleTicks == 1) {
      // Monitor smoother has finished fading down (~100ms); now mute insert
      // send path to flush host ringbuffer
      bridge.setCalibrationHoldMute(true);
    } else if (m_calSettleTicks == 0) {
      bridge.startHardwareProbe(8192, 48000);
    }
    return;
  }

  int64_t frames = -1;
  double snrDb = 0.0;
  bool timedOut = false;
  if (!bridge.pollHardwareProbe(frames, snrDb, timedOut)) {
    return;
  }

  if (timedOut || frames < 0) {
    m_calLastError = QStringLiteral(
        "Calibration timed out: no return impulse received from external host");
    finishHardwareCalibration(m_calRestoreBypass, false);
    log::LogService::instance().log(
        QStringLiteral("ExternalInsert"), QStringLiteral("CalibrateLatency"),
        QStringLiteral("Failed"),
        QStringLiteral("Hardware latency probe timed out: no return impulse "
                       "received from external host."),
        QStringLiteral("InsertBridge"),
        QString::fromStdString(bridge.config().clientName),
        QStringLiteral("{}"), QString(), QString(),
        log::ErrorCode::ExternalHostFailed, 0.0);
    emit externalInsertStatusChanged();
    return;
  }

  recordInsertLatencyCalibrationSample(frames, snrDb);
  ++m_calCompletedProbes;
  if (m_calCompletedProbes < m_calTargetProbes) {
    bridge.startHardwareProbe(8192, 48000);
    emit externalInsertStatusChanged();
    return;
  }

  finishHardwareCalibration(m_calRestoreBypass, false);
  const auto cand = bridge.latencyCalibrationCandidate();
  QJsonObject det;
  det.insert(QStringLiteral("recommended_frames"),
             static_cast<qint64>(cand.recommendedFrames));
  det.insert(QStringLiteral("spread_frames"),
             static_cast<qint64>(cand.spreadFrames));
  det.insert(QStringLiteral("peak_snr_db"), cand.peakSnrDb);
  det.insert(
      QStringLiteral("confidence"),
      QString::fromUtf8(
          engine::insert::ExternalInsertBridge::latencyConfidenceToString(
              cand.confidence)));
  det.insert(QStringLiteral("sample_count"),
             static_cast<int>(cand.sampleCount));
  log::LogService::instance().log(
      QStringLiteral("ExternalInsert"), QStringLiteral("CalibrateLatency"),
      cand.confidence == engine::insert::LatencyConfidence::High
          ? QStringLiteral("Success")
          : QStringLiteral("Warning"),
      QString("Hardware round-trip latency calibration completed: %1 frames "
              "(spread %2, SNR %3 dB, %4)")
          .arg(cand.recommendedFrames)
          .arg(cand.spreadFrames)
          .arg(cand.peakSnrDb, 0, 'f', 1)
          .arg(QString::fromUtf8(
              engine::insert::ExternalInsertBridge::latencyConfidenceToString(
                  cand.confidence))),
      QStringLiteral("InsertBridge"),
      QString::fromStdString(bridge.config().clientName),
      QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)));
  emit externalInsertStatusChanged();
}

void EngineController::recordInsertImpulseReturn(qint64 returnFrame) {
  if (!m_insertNode)
    return;
  m_insertNode->bridge().recordImpulseReturn(
      static_cast<uint64_t>(returnFrame),
      engine::insert::LatencySource::HardwareMeasured);
  const auto &b = m_insertNode->bridge();
  const double sr = b.config().sampleRate;
  const double reportedMs =
      (sr > 0.0)
          ? (static_cast<double>(b.reportedLatencyFrames()) * 1000.0 / sr)
          : 0.0;
  QJsonObject det;
  det.insert(QStringLiteral("host_name"),
             QString::fromStdString(b.config().clientName));
  det.insert(QStringLiteral("reported_latency_frames"),
             static_cast<int>(b.reportedLatencyFrames()));
  det.insert(QStringLiteral("reported_latency_ms"), reportedMs);
  det.insert(QStringLiteral("measured_latency_frames"),
             static_cast<int>(b.measuredLatencyFrames()));
  det.insert(QStringLiteral("measured_latency_ms"), b.measuredLatencyMs());
  det.insert(QStringLiteral("latency_source"),
             QString::fromUtf8(
                 engine::insert::ExternalInsertBridge::latencySourceToString(
                     b.latencySource())));
  log::LogService::instance().log(
      "ExternalInsert", "RecordImpulseReturn", "Success",
      QString(
          "Measured physical hardware round-trip latency: %1 frames (%2 ms).")
          .arg(b.measuredLatencyFrames())
          .arg(b.measuredLatencyMs(), 0, 'f', 2),
      "InsertBridge", QString::fromStdString(b.config().clientName),
      QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)));
  emit externalInsertStatusChanged();
}

void EngineController::beginInsertLatencyCalibration() {
  if (!m_insertNode)
    return;
  m_insertNode->bridge().beginLatencyCalibrationSession();
  emit externalInsertStatusChanged();
}

bool EngineController::recordInsertLatencyCalibrationSample(
    qint64 measuredFrames, double peakSnrDb) {
  if (!m_insertNode)
    return false;
  auto &b = m_insertNode->bridge();
  const bool stable = b.recordLatencyCalibrationSample(
      static_cast<int64_t>(measuredFrames), peakSnrDb);
  const auto cand = b.latencyCalibrationCandidate();
  if (!stable &&
      (cand.confidence == engine::insert::LatencyConfidence::Unstable ||
       cand.confidence == engine::insert::LatencyConfidence::LowSnr)) {
    log::LogService::instance().log(
        QStringLiteral("ExternalInsert"), QStringLiteral("LatencyCalibration"),
        QStringLiteral("Warning"),
        QString("Latency calibration held (%1): %2")
            .arg(QString::fromUtf8(
                     engine::insert::ExternalInsertBridge::
                         latencyConfidenceToString(cand.confidence)),
                 QString::fromStdString(cand.summary)),
        QStringLiteral("InsertBridge"),
        QString::fromStdString(b.config().clientName), QStringLiteral("{}"),
        QString(), QString(), log::ErrorCode::ExternalInsertLatencyUnstable,
        0.0);
  }
  emit externalInsertStatusChanged();
  return stable;
}

bool EngineController::confirmRecommendedInsertLatency(
    bool allowOverrideUnsafe) {
  if (!m_insertNode)
    return false;
  auto &b = m_insertNode->bridge();
  const bool applied = b.confirmRecommendedLatency(allowOverrideUnsafe);
  if (applied) {
    m_calLastError.clear();
    m_insertNode->delayBuffer().setDelayFrames(
        static_cast<size_t>(std::max<int64_t>(0, b.delayCompensationFrames())));
    const auto cand = b.latencyCalibrationCandidate();
    log::LogService::instance().log(
        QStringLiteral("ExternalInsert"), QStringLiteral("LatencyConfirm"),
        QStringLiteral("Success"),
        QString("Confirmed and applied %1 frames to DelayCompensationBuffer")
            .arg(cand.recommendedFrames),
        QStringLiteral("InsertBridge"),
        QString::fromStdString(b.config().clientName));
    emit externalInsertStatusChanged();
    emit diagnosticsChanged();
  }
  return applied;
}

void EngineController::cancelInsertLatencyCalibration() {
  if (!m_insertNode)
    return;
  m_calLastError.clear();
  if (m_calActive) {
    finishHardwareCalibration(m_calRestoreBypass, true);
  } else {
    m_insertNode->bridge().cancelLatencyCalibrationSession();
    if (m_pipeline) {
      m_pipeline->setCalibrationMonitorMute(false);
    }
  }
  emit externalInsertStatusChanged();
}

QVariantMap EngineController::getLatencyAlignmentReport() const {
  QVariantMap map;
  if (!m_insertNode)
    return map;
  const auto &b = m_insertNode->bridge();
  const auto cand = b.latencyCalibrationCandidate();
  map["reportedLatencyFrames"] = static_cast<int>(b.reportedLatencyFrames());
  map["latencyReported"] = b.hasReportedLatency();
  map["reportedLatencyText"] = QString::fromStdString(b.reportedLatencyText());
  map["measuredLatencyFrames"] = static_cast<int>(b.measuredLatencyFrames());
  map["measuredLatencyMs"] = b.measuredLatencyMs();
  map["delayCompensationFrames"] =
      static_cast<int>(m_insertNode->delayBuffer().delayFrames());
  map["latencySource"] = QString::fromUtf8(
      engine::insert::ExternalInsertBridge::latencySourceToString(
          b.latencySource()));
  map["sessionActive"] = cand.sessionActive;
  map["hasMeasurement"] = cand.hasMeasurement;
  map["confirmed"] = cand.confirmed;
  map["recommendedFrames"] =
      QVariant::fromValue(static_cast<qint64>(cand.recommendedFrames));
  map["minFrames"] = QVariant::fromValue(static_cast<qint64>(cand.minFrames));
  map["maxFrames"] = QVariant::fromValue(static_cast<qint64>(cand.maxFrames));
  map["spreadFrames"] =
      QVariant::fromValue(static_cast<qint64>(cand.spreadFrames));
  map["peakSnrDb"] = cand.peakSnrDb;
  map["sampleCount"] = static_cast<int>(cand.sampleCount);
  map["confidence"] = static_cast<int>(cand.confidence);
  map["confidenceText"] = QString::fromUtf8(
      engine::insert::ExternalInsertBridge::latencyConfidenceToString(
          cand.confidence));
  map["summary"] = QString::fromStdString(cand.summary);
  return map;
}

QVariantMap EngineController::getExternalInsertStatus() const {
  QVariantMap map;
  if (!m_insertNode)
    return map;
  const auto &b = m_insertNode->bridge();
  const auto &cfg = b.config();
  const auto trDiag = b.transportDiagnostics();

  map["state"] = static_cast<int>(b.state());
  map["stateText"] = QString::fromUtf8(
      engine::insert::ExternalInsertBridge::stateToString(b.state()));
  map["displayStatus"] = externalInsertDisplayStatus();
  map["statusSeverity"] = externalInsertStatusSeverity();
  map["healthWarning"] = externalInsertHealthWarning();
  map["isBypassed"] = isExternalInsertBypassed();
  map["clientName"] = QString::fromStdString(cfg.clientName);
  map["sendPortL"] = QString::fromStdString(cfg.sendPortL);
  map["sendPortR"] = QString::fromStdString(cfg.sendPortR);
  map["returnPortL"] = QString::fromStdString(cfg.returnPortL);
  map["returnPortR"] = QString::fromStdString(cfg.returnPortR);
  map["sampleRate"] = cfg.sampleRate;
  map["bufferSize"] = static_cast<int>(cfg.bufferSize);
  map["reportedLatencyFrames"] = static_cast<int>(b.reportedLatencyFrames());
  map["latencyReported"] = b.hasReportedLatency();
  map["reportedLatencyText"] = QString::fromStdString(b.reportedLatencyText());
  map["measuredLatencyFrames"] = static_cast<int>(b.measuredLatencyFrames());
  map["measuredLatencyMs"] = b.measuredLatencyMs();
  map["delayCompensationFrames"] =
      static_cast<int>(m_insertNode->delayBuffer().delayFrames());
  map["latencySource"] = QString::fromUtf8(
      engine::insert::ExternalInsertBridge::latencySourceToString(
          b.latencySource()));
  map["insertPosition"] =
      m_externalInsertPosition.load(std::memory_order_relaxed);
  map["disconnectPolicy"] = static_cast<int>(b.disconnectPolicy());
  map["pluginName"] = QString::fromStdString(cfg.pluginName);
  map["pluginUri"] = QString::fromStdString(cfg.pluginUri);
  map["hostPresetReference"] = QString::fromStdString(cfg.hostPresetReference);
  map["xrunCount"] = static_cast<int>(b.xrunCount());
  map["lastError"] = QString::fromStdString(b.lastError());
  map["transportConnected"] = trDiag.connected;
  map["transportSimulationMode"] = trDiag.simulationMode;
  map["transportResolvedPorts"] = static_cast<int>(trDiag.resolvedTargetPorts);
  map["transportActiveLinks"] = static_cast<int>(trDiag.activeLinksCreated);
  map["transportError"] = QString::fromStdString(trDiag.errorDetail);
  map["returnRingBufferedFrames"] =
      static_cast<int>(trDiag.returnRingBufferedFrames);
  map["returnRingCapacityFrames"] =
      static_cast<int>(trDiag.returnRingCapacityFrames);
  map["returnRingOverflowCount"] = QVariant::fromValue(
      static_cast<qulonglong>(trDiag.returnRingOverflowCount));

  return map;
}

void EngineController::disconnectExternalInsert() {
  if (!m_insertNode)
    return;
  if (m_calActive) {
    finishHardwareCalibration(false, true);
  }
  m_insertStallTicks = 0;
  m_insertXRunHoldTicks = 0;
  m_calLastError.clear();
  m_insertNode->bridge().handleDisconnect();
  syncExternalInsertBypassToPipeline(true);
  log::LogService::instance().log(
      "ExternalInsert", "Disconnect", "Success",
      "External insert host disconnected by user.", "InsertBridge",
      QString::fromStdString(m_insertNode->bridge().config().clientName));
  emit externalInsertStatusChanged();
  emit diagnosticsChanged();
}

bool EngineController::reconnectExternalInsert() {
  if (!m_insertNode)
    return false;
  const auto cfg = m_insertNode->bridge().config();
  if (cfg.clientName.empty()) {
    return false;
  }
  return configureExternalInsertWithMetadata(
      QString::fromStdString(cfg.clientName),
      QString::fromStdString(cfg.sendPortL),
      QString::fromStdString(cfg.sendPortR),
      QString::fromStdString(cfg.returnPortL),
      QString::fromStdString(cfg.returnPortR), cfg.sampleRate,
      static_cast<int>(cfg.bufferSize),
      static_cast<int>(cfg.reportedLatencyFrames), cfg.latencyReported,
      QString::fromStdString(cfg.pluginName),
      QString::fromStdString(cfg.pluginUri),
      QString::fromStdString(cfg.hostPresetReference));
}

void EngineController::resetInsertXRuns() {
  if (!m_insertNode)
    return;
  if (m_insertTransport) {
    const auto diag = m_insertTransport->diagnostics();
    m_lastObservedTransportXRuns = diag.xrunOrUnderruns;
    m_lastObservedReturnOverflows = diag.returnRingOverflowCount;
  }
  m_insertXRunHoldTicks = 0;
  m_insertStallTicks = 0;
  m_calLastError.clear();
  m_insertNode->bridge().resetXRunCount();
  emit externalInsertStatusChanged();
  emit diagnosticsChanged();
}

void EngineController::simulateInsertDisconnect() {
  if (!m_insertNode)
    return;
  m_insertNode->bridge().handleDisconnect();
  log::LogService::instance().log(
      "ExternalInsert", "Disconnect", "Warning",
      "External host disconnected or port lost. Engaged automatic bypass.",
      "InsertBridge",
      QString::fromStdString(m_insertNode->bridge().config().clientName));
  emit externalInsertStatusChanged();
}

void EngineController::simulateInsertRecovery() {
  if (!m_insertNode)
    return;
  m_insertNode->bridge().handleRecovery();
  log::LogService::instance().log(
      "ExternalInsert", "Recovery",
      m_insertNode->bridge().state() == engine::insert::InsertState::Connected
          ? "Success"
          : "Failed",
      "Attempted external host reconnection.", "InsertBridge",
      QString::fromStdString(m_insertNode->bridge().config().clientName));
  emit externalInsertStatusChanged();
}

void EngineController::setInsertDelayCompensation(int frames) {
  if (!m_insertNode)
    return;
  m_insertNode->setDelayCompensationFrames(
      static_cast<size_t>(std::max(0, frames)));
  emit externalInsertStatusChanged();
}

// =========================================================================
// Phase 3: Common Preset Management (Specification Section 11.1)
// =========================================================================

QStringList EngineController::listPresets(const QString &category) const {
  return m_presetManager.listPresets(category);
}

bool EngineController::savePreset(const QString &category,
                                  const QString &presetName,
                                  const QVariantMap &data) {
  QJsonObject json = QJsonObject::fromVariantMap(data);
  bool ok = m_presetManager.savePreset(category, presetName, json);
  if (ok) {
    log::LogService::instance().log(
        "PresetManagement", "SavePreset", "Success",
        QString("Preset '%1' saved successfully under category '%2'.")
            .arg(presetName, category),
        category, presetName);
    emit presetManagementChanged();
  } else {
    log::LogService::instance().log(
        "PresetManagement", "SavePreset", "Failed",
        QString("Failed to save preset '%1' under category '%2'.")
            .arg(presetName, category),
        category, presetName);
  }
  return ok;
}

QVariantMap EngineController::loadPreset(const QString &category,
                                         const QString &presetName) {
  QJsonObject json = m_presetManager.loadPreset(category, presetName);
  return json.toVariantMap();
}

bool EngineController::deletePreset(const QString &category,
                                    const QString &presetName) {
  bool ok = m_presetManager.deletePreset(category, presetName);
  if (ok) {
    log::LogService::instance().log(
        "PresetManagement", "DeletePreset", "Success",
        QString("Preset '%1' deleted from category '%2'.")
            .arg(presetName, category),
        category, presetName);
    emit presetManagementChanged();
  }
  return ok;
}

bool EngineController::applyListeningCorrectionJson(
    const QJsonObject &obj, const QString &presetLabel) {
  std::vector<ParametricEQ::BandConfig> lVec;
  std::vector<ParametricEQ::BandConfig> rVec;
  QStringList unsupportedFilters;

  if (obj.contains("left_bands")) {
    parsePresetChannelBands(obj["left_bands"].toArray(), QStringLiteral("L"),
                            lVec, unsupportedFilters);
  } else if (obj.contains("bands")) {
    parsePresetChannelBands(obj["bands"].toArray(), QStringLiteral("L"), lVec,
                            unsupportedFilters);
  }
  if (obj.contains("right_bands")) {
    parsePresetChannelBands(obj["right_bands"].toArray(), QStringLiteral("R"),
                            rVec, unsupportedFilters);
  } else if (obj.contains("bands")) {
    parsePresetChannelBands(obj["bands"].toArray(), QStringLiteral("R"), rVec,
                            unsupportedFilters);
  }

  const double preampDb = extractPresetPreampDb(obj);
  const auto report = m_uiListeningCorrection.importBandsWithReport(lVec, rVec);
  m_uiListeningCorrection.setPreampDb(preampDb);

  std::array<ParametricEQ::BandConfig, ParametricEQ::BANDS_PER_CHANNEL>
      lBands{};
  std::array<ParametricEQ::BandConfig, ParametricEQ::BANDS_PER_CHANNEL>
      rBands{};
  for (size_t b = 0; b < ParametricEQ::BANDS_PER_CHANNEL; ++b) {
    lBands[b] = m_uiListeningCorrection.leftBand(b);
    rBands[b] = m_uiListeningCorrection.rightBand(b);
  }

  if (m_pipeline) {
    m_pipeline->paramMailbox().applyListeningBands(
        lBands, rBands, static_cast<float>(preampDb));
    m_pipeline->invalidateLevel1Measurement();
  }

  const QString effectiveLabel =
      presetLabel.isEmpty() ? QStringLiteral("Custom") : presetLabel;
  recordPresetImportReport(QStringLiteral("ListeningCorrection"),
                           QStringLiteral("Listening Correction"),
                           QStringLiteral("ImportListeningPeq"), effectiveLabel,
                           report, unsupportedFilters, preampDb);

  m_listeningPresetName = effectiveLabel;
  emit listeningPresetChanged(m_listeningPresetName);
  emit peqParametersChanged();
  emit diagnosticsChanged();
  return true;
}

bool EngineController::applyPeqBandsFromJson(const QJsonObject &peq,
                                             const QString &presetLabel) {
  std::vector<ParametricEQ::BandConfig> leftVec;
  std::vector<ParametricEQ::BandConfig> rightVec;
  QStringList unsupportedFilters;

  if (peq.contains("left_bands")) {
    parsePresetChannelBands(peq["left_bands"].toArray(), QStringLiteral("L"),
                            leftVec, unsupportedFilters);
  } else if (peq.contains("leftBands")) {
    parsePresetChannelBands(peq["leftBands"].toArray(), QStringLiteral("L"),
                            leftVec, unsupportedFilters);
  } else if (peq.contains("bands")) {
    parsePresetChannelBands(peq["bands"].toArray(), QStringLiteral("L"),
                            leftVec, unsupportedFilters);
  }

  if (peq.contains("right_bands")) {
    parsePresetChannelBands(peq["right_bands"].toArray(), QStringLiteral("R"),
                            rightVec, unsupportedFilters);
  } else if (peq.contains("rightBands")) {
    parsePresetChannelBands(peq["rightBands"].toArray(), QStringLiteral("R"),
                            rightVec, unsupportedFilters);
  } else if (peq.contains("bands")) {
    parsePresetChannelBands(peq["bands"].toArray(), QStringLiteral("R"),
                            rightVec, unsupportedFilters);
  }

  const double preampDb = extractPresetPreampDb(peq);
  const auto report = m_uiPeq.importBandsWithReport(leftVec, rightVec);
  m_uiPeq.setPreampDb(preampDb);

  if (m_pipeline) {
    std::array<engine::dsp::ContinuousDspParameters::PeqBandConfig, 24>
        mailLeft{};
    std::array<engine::dsp::ContinuousDspParameters::PeqBandConfig, 24>
        mailRight{};
    for (size_t b = 0; b < ParametricEQ::BANDS_PER_CHANNEL; ++b) {
      const auto &lb = m_uiPeq.leftBand(b);
      mailLeft[b].frequency = static_cast<float>(lb.frequency);
      mailLeft[b].gainDb = static_cast<float>(lb.gainDb);
      mailLeft[b].Q = static_cast<float>(lb.Q);
      mailLeft[b].type = static_cast<uint8_t>(lb.type);
      mailLeft[b].enabled = lb.enabled ? 1 : 0;
      mailLeft[b].modified = 1;

      const auto &rb = m_uiPeq.rightBand(b);
      mailRight[b].frequency = static_cast<float>(rb.frequency);
      mailRight[b].gainDb = static_cast<float>(rb.gainDb);
      mailRight[b].Q = static_cast<float>(rb.Q);
      mailRight[b].type = static_cast<uint8_t>(rb.type);
      mailRight[b].enabled = rb.enabled ? 1 : 0;
      mailRight[b].modified = 1;
    }
    m_pipeline->paramMailbox().applyPeqPreset(mailLeft, mailRight,
                                              static_cast<float>(preampDb));
    m_pipeline->invalidateLevel1Measurement();
  }

  const QString effectiveLabel =
      presetLabel.isEmpty() ? QStringLiteral("MasterPEQ") : presetLabel;
  recordPresetImportReport(QStringLiteral("MasterPEQ"),
                           QStringLiteral("Master PEQ"),
                           QStringLiteral("ImportMasterPeq"), effectiveLabel,
                           report, unsupportedFilters, preampDb);

  if (peq.contains("enabled")) {
    setDspNodeBypass("PEQ", !peq["enabled"].toBool(false));
  } else if (peq.contains("bypassed")) {
    setDspNodeBypass("PEQ", peq["bypassed"].toBool(true));
  }
  if (m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }
  emit peqParametersChanged();
  emit diagnosticsChanged();
  return true;
}

void EngineController::recordPresetImportReport(
    const QString &targetKey, const QString &targetDisplay,
    const QString &logOperation, const QString &presetLabel,
    const ParametricEQ::BandImportReport &report,
    const QStringList &unsupportedFilters, double preampDb) {
  const bool hasUnsupported = !unsupportedFilters.isEmpty();
  QString summaryMsg;
  if (report.truncated || hasUnsupported) {
    QStringList parts;
    if (report.truncated) {
      parts << QString("truncated %1L/%2R excess bands (limit %3/ch)")
                   .arg(report.overflowLeft)
                   .arg(report.overflowRight)
                   .arg(ParametricEQ::BANDS_PER_CHANNEL);
    }
    if (hasUnsupported) {
      parts << QString("skipped %1 unsupported filter type(s): %2")
                   .arg(unsupportedFilters.size())
                   .arg(unsupportedFilters.join(QStringLiteral(", ")));
    }
    summaryMsg = QString("%1 imported %2L/%3R bands: %4.")
                     .arg(targetDisplay)
                     .arg(report.requestedLeft)
                     .arg(report.requestedRight)
                     .arg(parts.join(QStringLiteral("; ")));
  } else {
    summaryMsg = QStringLiteral("Imported cleanly within 16-band DSP limit.");
  }

  {
    std::lock_guard<std::mutex> lock(m_presetReportMutex);
    m_lastPresetImportReport.clear();
    m_lastPresetImportReport["target"] = targetKey;
    m_lastPresetImportReport["requestedLeftBands"] =
        static_cast<int>(report.requestedLeft);
    m_lastPresetImportReport["requestedRightBands"] =
        static_cast<int>(report.requestedRight);
    m_lastPresetImportReport["activeLimitPerChannel"] =
        static_cast<int>(ParametricEQ::BANDS_PER_CHANNEL);
    m_lastPresetImportReport["overflowLeftBands"] =
        static_cast<int>(report.overflowLeft);
    m_lastPresetImportReport["overflowRightBands"] =
        static_cast<int>(report.overflowRight);
    m_lastPresetImportReport["truncatedCountLeft"] =
        static_cast<int>(report.overflowLeft);
    m_lastPresetImportReport["truncatedCountRight"] =
        static_cast<int>(report.overflowRight);
    m_lastPresetImportReport["truncated"] = report.truncated;
    m_lastPresetImportReport["unsupportedFilterCount"] =
        unsupportedFilters.size();
    m_lastPresetImportReport["unsupportedFilterTypes"] = unsupportedFilters;
    m_lastPresetImportReport["preampDb"] = preampDb;
    m_lastPresetImportReport["message"] = summaryMsg;
  }

  if (report.truncated || hasUnsupported) {
    QJsonObject det;
    det.insert(QStringLiteral("target"), targetKey);
    det.insert(QStringLiteral("requested_left"),
               static_cast<int>(report.requestedLeft));
    det.insert(QStringLiteral("requested_right"),
               static_cast<int>(report.requestedRight));
    det.insert(QStringLiteral("truncated_left"),
               static_cast<int>(report.overflowLeft));
    det.insert(QStringLiteral("truncated_right"),
               static_cast<int>(report.overflowRight));
    det.insert(QStringLiteral("unsupported_filter_count"),
               unsupportedFilters.size());
    det.insert(QStringLiteral("unsupported_filters"),
               QJsonArray::fromStringList(unsupportedFilters));
    log::LogService::instance().log(
        QStringLiteral("PresetManagement"), logOperation,
        QStringLiteral("Warning"), summaryMsg, QStringLiteral("Preset"),
        presetLabel,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
        QString(), QString(), log::ErrorCode::PresetTruncatedWarn, 0.0);
    emit presetImportWarning(targetKey, static_cast<int>(report.requestedLeft),
                             static_cast<int>(report.requestedRight),
                             static_cast<int>(ParametricEQ::BANDS_PER_CHANNEL),
                             static_cast<int>(report.overflowLeft),
                             static_cast<int>(report.overflowRight),
                             summaryMsg);
  }
}

bool EngineController::applyExternalInsertJson(const QJsonObject &obj) {
  QString client = obj["client_name"].toString();
  QString sendL = obj["send_port_l"].toString();
  QString sendR = obj["send_port_r"].toString();
  QString retL = obj["return_port_l"].toString();
  QString retR = obj["return_port_r"].toString();
  double sRate = obj["sample_rate"].toDouble(48000.0);
  int bSize = obj["buffer_size"].toInt(256);
  int repLat = obj["reported_latency_frames"].toInt(0);
  bool latRep = obj.contains("latency_reported")
                    ? obj["latency_reported"].toBool(true)
                    : true;
  int delayComp = obj["delay_compensation_frames"].toInt(0);
  QString pluginName = obj["plugin_name"].toString();
  QString pluginUri = obj["plugin_uri"].toString();
  QString hostPresetRef = obj["host_preset_reference"].toString();

  bool ok = true;
  if (!client.isEmpty()) {
    ok = configureExternalInsertWithMetadata(
        client, sendL, sendR, retL, retR, sRate, bSize, repLat, latRep,
        pluginName, pluginUri, hostPresetRef);
    if (ok) {
      setInsertDelayCompensation(delayComp);
    }
  }
  if (obj.contains("insert_position")) {
    setExternalInsertPosition(obj["insert_position"].toInt(4));
  }
  if (obj.contains("disconnect_policy")) {
    setExternalInsertDisconnectPolicy(obj["disconnect_policy"].toInt(0));
  }
  return ok;
}

bool EngineController::applyMasterDspJson(const QJsonObject &obj) {
  if (obj.contains("geq")) {
    const QJsonObject geq = obj["geq"].toObject();
    const QJsonArray gains = geq["gains"].toArray();
    for (int b = 0; b < std::min<int>(static_cast<int>(gains.size()), 32);
         ++b) {
      setGeqBandGain(b, gains[b].toDouble(0.0));
    }
    if (geq.contains("band_enabled")) {
      const QJsonArray enabledArr = geq["band_enabled"].toArray();
      for (int b = 0;
           b < std::min<int>(static_cast<int>(enabledArr.size()), 32); ++b) {
        setGeqBandEnabled(b, enabledArr[b].toBool(true));
      }
    }
    if (geq.contains("enabled")) {
      setDspNodeBypass("GEQ", !geq["enabled"].toBool(false));
    } else if (geq.contains("bypassed")) {
      setDspNodeBypass("GEQ", geq["bypassed"].toBool(true));
    }
  }
  if (obj.contains("peq")) {
    QJsonObject peq = obj["peq"].toObject();
    if (!peq.contains("preamp_db") && !peq.contains("preampDb") &&
        !peq.contains("preamp") &&
        (obj.contains("preamp_db") || obj.contains("preampDb") ||
         obj.contains("preamp"))) {
      peq["preamp_db"] = extractPresetPreampDb(obj);
    }
    applyPeqBandsFromJson(peq, QStringLiteral("MasterPEQ"));
  }
  if (obj.contains("compressor")) {
    const QJsonObject comp = obj["compressor"].toObject();
    setCompressorParams(
        comp.contains("threshold_db") ? comp["threshold_db"].toDouble(-12.0)
                                      : comp["thresholdDb"].toDouble(-12.0),
        comp["ratio"].toDouble(2.0),
        comp.contains("attack_ms") ? comp["attack_ms"].toDouble(20.0)
                                   : comp["attackMs"].toDouble(20.0),
        comp.contains("release_ms") ? comp["release_ms"].toDouble(100.0)
                                    : comp["releaseMs"].toDouble(100.0),
        comp.contains("makeup_db") ? comp["makeup_db"].toDouble(0.0)
                                   : comp["makeupGainDb"].toDouble(0.0),
        comp.contains("knee_db") ? comp["knee_db"].toDouble(3.0)
                                 : comp["kneeDb"].toDouble(3.0));
    if (comp.contains("enabled")) {
      setDspNodeBypass("Compressor", !comp["enabled"].toBool());
    } else if (comp.contains("bypassed")) {
      setDspNodeBypass("Compressor", comp["bypassed"].toBool(true));
    }
  }
  if (obj.contains("limiter")) {
    const QJsonObject lim = obj["limiter"].toObject();
    setLimiterParams(
        lim.contains("ceiling_db") ? lim["ceiling_db"].toDouble(-0.1)
                                   : lim["ceilingDb"].toDouble(-0.1),
        lim.contains("release_ms") ? lim["release_ms"].toDouble(50.0)
                                   : lim["releaseMs"].toDouble(50.0),
        lim.contains("lookahead_ms") ? lim["lookahead_ms"].toDouble(1.0)
                                     : lim["lookaheadMs"].toDouble(1.0));
    if (lim.contains("enabled")) {
      setDspNodeBypass("Limiter", !lim["enabled"].toBool());
    } else if (lim.contains("bypassed")) {
      setDspNodeBypass("Limiter", lim["bypassed"].toBool(true));
    }
  }
  if (obj.contains("reverb")) {
    const QJsonObject rev = obj["reverb"].toObject();
    const double decaySec =
        rev.contains("decay_seconds")
            ? rev["decay_seconds"].toDouble(-1.0)
            : (rev.contains("decay_s") ? rev["decay_s"].toDouble(-1.0) : -1.0);
    setReverbParams(
        rev.contains("room_size") ? rev["room_size"].toDouble(0.7)
                                  : rev["roomSize"].toDouble(0.7),
        rev.contains("damping") ? rev["damping"].toDouble(0.3)
                                : rev["damping"].toDouble(0.3),
        rev.contains("wet_level") ? rev["wet_level"].toDouble(0.2)
                                  : rev["wetLevel"].toDouble(0.2),
        rev.contains("predelay_ms") ? rev["predelay_ms"].toDouble(0.0)
                                    : rev["predelayMs"].toDouble(0.0),
        rev.contains("tail_preserving") ? rev["tail_preserving"].toBool(true)
                                        : rev["tailPreserving"].toBool(true),
        decaySec);
    if (rev.contains("enabled")) {
      setDspNodeBypass("Reverb", !rev["enabled"].toBool());
    } else if (rev.contains("bypassed")) {
      setDspNodeBypass("Reverb", rev["bypassed"].toBool(true));
    }
  }
  if (obj.contains("filter")) {
    const QJsonObject flt = obj["filter"].toObject();
    setFilterParams(
        flt.contains("hpf_frequency") ? flt["hpf_frequency"].toDouble(20.0)
                                      : flt["hpfFrequency"].toDouble(20.0),
        flt.contains("hpf_enabled") ? flt["hpf_enabled"].toBool(false)
                                    : flt["hpfEnabled"].toBool(false),
        flt.contains("hpf_slope") ? flt["hpf_slope"].toInt(0)
                                  : flt["hpfSlope"].toInt(0),
        flt.contains("lpf_frequency") ? flt["lpf_frequency"].toDouble(20000.0)
                                      : flt["lpfFrequency"].toDouble(20000.0),
        flt.contains("lpf_enabled") ? flt["lpf_enabled"].toBool(false)
                                    : flt["lpfEnabled"].toBool(false),
        flt.contains("lpf_slope") ? flt["lpf_slope"].toInt(0)
                                  : flt["lpfSlope"].toInt(0),
        flt.contains("hpf_q") ? flt["hpf_q"].toDouble(0.70710678)
                              : flt["hpfQ"].toDouble(0.70710678),
        flt.contains("lpf_q") ? flt["lpf_q"].toDouble(0.70710678)
                              : flt["lpfQ"].toDouble(0.70710678));
    if (flt.contains("enabled")) {
      setDspNodeBypass("Filter", !flt["enabled"].toBool(false));
    } else if (flt.contains("bypassed")) {
      setDspNodeBypass("Filter", flt["bypassed"].toBool(true));
    }
  }
  if (m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }
  return true;
}

bool EngineController::applyAudioDeviceJson(const QJsonObject &obj) {
  if (obj.contains("backend")) {
    const QString bk = obj["backend"].toString();
    if (bk.compare(QStringLiteral("JACK"), Qt::CaseInsensitive) == 0 ||
        bk.compare(QStringLiteral("PipeWire"), Qt::CaseInsensitive) == 0) {
      setAudioBackend(bk);
    }
  }
  if (obj.contains("target_device")) {
    const QString dev = obj["target_device"].toString();
    selectOutputDevice(dev.isEmpty() ? QStringLiteral("default") : dev);
  }
  if (obj.contains("buffer_size")) {
    const int bf = obj["buffer_size"].toInt(256);
    if (bf > 0) {
      setOutputBufferFrames(bf);
    }
  }
  if (obj.contains("output_pcm_format")) {
    setOutputPcmFormat(
        obj["output_pcm_format"].toString(QStringLiteral("F32LE")));
  }
  if (obj.contains("live_dither_enabled")) {
    setLiveDitherEnabled(obj["live_dither_enabled"].toBool(true));
  }
  if (obj.contains("fixed_graph_sample_rate")) {
    setFixedGraphSampleRate(obj["fixed_graph_sample_rate"].toDouble(48000.0));
  } else if (obj.contains("graph_sample_rate")) {
    setFixedGraphSampleRate(obj["graph_sample_rate"].toDouble(48000.0));
  } else if (obj.contains("sample_rate")) {
    setFixedGraphSampleRate(obj["sample_rate"].toDouble(48000.0));
  }
  if (obj.contains("direct_mode")) {
    setDirectModeEnabled(obj["direct_mode"].toBool(false));
  }
  if (obj.contains("output_routing_mode")) {
    setOutputRoutingMode(obj["output_routing_mode"].toInt(0));
  }
  if (obj.contains("listening_volume")) {
    setListeningVolume(obj["listening_volume"].toDouble(1.0));
  }
  if (obj.contains("render_monitor_volume")) {
    setRenderMonitorVolume(obj["render_monitor_volume"].toDouble(1.0));
  }
  return true;
}

bool EngineController::applyPresetProfile(const QString &category,
                                          const QString &presetName) {
  if (category == engine::preset::PresetCategories::ListeningCorrection) {
    const bool ok = setListeningPreset(presetName);
    if (ok) {
      emit presetManagementChanged();
    }
    return ok;
  }

  QJsonObject obj = m_presetManager.loadPreset(category, presetName);
  if (obj.isEmpty()) {
    QJsonObject det;
    det.insert(QStringLiteral("preset_id"), presetName);
    det.insert(QStringLiteral("category"), category);
    det.insert(QStringLiteral("stage"), QStringLiteral("preset_load"));
    log::LogService::instance().log(
        "PresetManagement", "ApplyPreset", "Failed",
        QString("Preset '%1' not found in category '%2'.")
            .arg(presetName, category),
        category, presetName,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
        QString(), QString(), log::ErrorCode::PresetNotFound, 0.0);
    return false;
  }

  if (category == engine::preset::PresetCategories::ExternalInsert) {
    return applyExternalInsertJson(obj);
  }

  if (category == engine::preset::PresetCategories::AudioDevice) {
    const bool ok = applyAudioDeviceJson(obj);
    if (ok) {
      log::LogService::instance().log(
          "PresetManagement", "ApplyPreset", "Success",
          QString("Applied Audio Device preset '%1'.").arg(presetName),
          category, presetName);
      emit presetManagementChanged();
    }
    return ok;
  }

  if (category == engine::preset::PresetCategories::MasterDsp) {
    applyMasterDspJson(obj);
    QJsonObject snapDet;
    snapDet.insert(QStringLiteral("preset_id"), presetName);
    snapDet.insert(QStringLiteral("category"), category);
    snapDet.insert(QStringLiteral("snapshot"), obj);
    log::LogService::instance().log(
        "PresetManagement", "ApplyPreset", "Success",
        QString("Applied Master DSP preset '%1'.").arg(presetName), category,
        presetName,
        QString::fromUtf8(
            QJsonDocument(snapDet).toJson(QJsonDocument::Compact)));
    emit presetManagementChanged();
    return true;
  }

  return false;
}

QVariantMap
EngineController::captureCurrentStateAsPreset(const QString &category) {
  QJsonObject obj;
  obj["category"] = category;
  obj["format_version"] = 1;

  if (category == engine::preset::PresetCategories::ListeningCorrection) {
    auto serializeListening = [&](bool isRight) {
      QJsonArray arr;
      const auto allBands = m_uiListeningCorrection.exportBands(isRight);
      for (size_t i = 0; i < allBands.size(); ++i) {
        const auto &b = allBands[i];
        QJsonObject bo;
        bo["index"] = static_cast<int>(i);
        bo["frequency"] = b.frequency;
        bo["gain_db"] = b.gainDb;
        bo["q"] = b.Q;
        bo["type"] = static_cast<int>(b.type);
        bo["enabled"] = b.enabled;
        arr.append(bo);
      }
      return arr;
    };
    const QJsonArray leftArr = serializeListening(false);
    obj["left_bands"] = leftArr;
    obj["right_bands"] = serializeListening(true);
    obj["bands"] = leftArr;
    obj["preset_name"] = m_listeningPresetName;
    if (std::abs(m_uiListeningCorrection.preampDb()) > 1e-6) {
      obj["preamp_db"] = m_uiListeningCorrection.preampDb();
    }
  } else if (category == engine::preset::PresetCategories::ExternalInsert) {
    if (m_insertNode) {
      const auto &cfg = m_insertNode->bridge().config();
      obj["client_name"] = QString::fromStdString(cfg.clientName);
      obj["send_port_l"] = QString::fromStdString(cfg.sendPortL);
      obj["send_port_r"] = QString::fromStdString(cfg.sendPortR);
      obj["return_port_l"] = QString::fromStdString(cfg.returnPortL);
      obj["return_port_r"] = QString::fromStdString(cfg.returnPortR);
      obj["sample_rate"] = cfg.sampleRate;
      obj["buffer_size"] = static_cast<int>(cfg.bufferSize);
      obj["reported_latency_frames"] =
          static_cast<int>(m_insertNode->bridge().reportedLatencyFrames());
      obj["latency_reported"] = m_insertNode->bridge().hasReportedLatency();
      obj["delay_compensation_frames"] =
          static_cast<int>(m_insertNode->delayBuffer().delayFrames());
      obj["plugin_name"] = QString::fromStdString(cfg.pluginName);
      obj["plugin_uri"] = QString::fromStdString(cfg.pluginUri);
      obj["host_preset_reference"] =
          QString::fromStdString(cfg.hostPresetReference);
      obj["insert_position"] =
          m_externalInsertPosition.load(std::memory_order_relaxed);
      obj["disconnect_policy"] =
          static_cast<int>(m_insertNode->bridge().disconnectPolicy());
    }
  } else if (category == engine::preset::PresetCategories::AudioDevice) {
    obj["backend"] = m_activeAudioBackend;
    obj["target_device"] =
        m_audioOutput ? QString::fromStdString(m_audioOutput->targetDeviceId())
                      : QString();
    obj["output_pcm_format"] = outputPcmFormat();
    obj["live_dither_enabled"] = isLiveDitherEnabled();
    obj["sample_rate"] = graphSampleRate();
    obj["graph_sample_rate"] = graphSampleRate();
    obj["fixed_graph_sample_rate"] =
        m_fixedGraphSampleRate.load(std::memory_order_relaxed);
    obj["buffer_size"] =
        m_audioOutput
            ? static_cast<int>(m_audioOutput->diagnostics().bufferFrames)
            : 256;
    obj["direct_mode"] = m_directModeEnabled.load(std::memory_order_relaxed);
    obj["output_routing_mode"] =
        m_outputRoutingMode.load(std::memory_order_relaxed);
    obj["listening_volume"] = listeningVolume();
    obj["render_monitor_volume"] = renderMonitorVolume();
  } else if (category == engine::preset::PresetCategories::MasterDsp) {
    {
      QJsonObject geq;
      geq["enabled"] = !m_geqBypassed.load(std::memory_order_relaxed);
      QJsonArray gains;
      QJsonArray bandEnabled;
      for (int b = 0; b < 32; ++b) {
        gains.append(m_uiGeq.bandGain(static_cast<size_t>(b)));
        bandEnabled.append(m_uiGeq.isBandEnabled(static_cast<size_t>(b)));
      }
      geq["gains"] = gains;
      geq["band_enabled"] = bandEnabled;
      obj["geq"] = geq;
    }
    {
      QJsonObject peq;
      peq["enabled"] = !m_peqBypassed.load(std::memory_order_relaxed);
      auto serializeChannel = [&](bool isRight) {
        QJsonArray arr;
        const auto allBands = m_uiPeq.exportBands(isRight);
        for (size_t b = 0; b < allBands.size(); ++b) {
          const auto &band = allBands[b];
          QJsonObject bo;
          bo["index"] = static_cast<int>(b);
          bo["frequency"] = band.frequency;
          bo["gain_db"] = band.gainDb;
          bo["q"] = band.Q;
          bo["type"] = static_cast<int>(band.type);
          bo["enabled"] = band.enabled;
          arr.append(bo);
        }
        return arr;
      };
      peq["left_bands"] = serializeChannel(false);
      peq["right_bands"] = serializeChannel(true);
      if (std::abs(m_uiPeq.preampDb()) > 1e-6) {
        peq["preamp_db"] = m_uiPeq.preampDb();
      }
      obj["peq"] = peq;
    }
    {
      QJsonObject comp;
      comp["enabled"] = !m_compBypassed.load(std::memory_order_relaxed);
      comp["threshold_db"] = m_uiComp.thresholdDb();
      comp["ratio"] = m_uiComp.ratio();
      comp["attack_ms"] = m_uiComp.attackMs();
      comp["release_ms"] = m_uiComp.releaseMs();
      comp["makeup_db"] = m_uiComp.makeupGainDb();
      comp["knee_db"] = m_uiComp.kneeDb();
      obj["compressor"] = comp;
    }
    {
      QJsonObject lim;
      lim["enabled"] = !m_limiterBypassed.load(std::memory_order_relaxed);
      lim["ceiling_db"] = m_uiLimiter.ceilingDb();
      lim["release_ms"] = m_uiLimiter.releaseMs();
      lim["lookahead_ms"] = m_uiLimiter.lookaheadMs();
      obj["limiter"] = lim;
    }
    {
      QJsonObject flt;
      flt["enabled"] = !m_filterBypassed.load(std::memory_order_relaxed);
      flt["hpf_enabled"] = m_uiFilter.isHpfEnabled();
      flt["hpf_frequency"] = m_uiFilter.hpfFrequency();
      flt["hpf_slope"] = static_cast<int>(m_uiFilter.hpfSlope());
      flt["hpf_q"] = m_uiFilter.hpfQ();
      flt["lpf_enabled"] = m_uiFilter.isLpfEnabled();
      flt["lpf_frequency"] = m_uiFilter.lpfFrequency();
      flt["lpf_slope"] = static_cast<int>(m_uiFilter.lpfSlope());
      flt["lpf_q"] = m_uiFilter.lpfQ();
      obj["filter"] = flt;
    }
    {
      QJsonObject rev;
      rev["enabled"] = !m_reverbBypassed.load(std::memory_order_relaxed);
      rev["room_size"] = m_uiReverb.roomSize();
      rev["damping"] = m_uiReverb.damping();
      rev["wet_level"] = m_uiReverb.wetLevel();
      rev["predelay_ms"] = m_uiReverb.predelayMs();
      rev["tail_preserving"] = m_uiReverb.isTailPreserving();
      if (m_uiReverb.usesExplicitDecay()) {
        rev["decay_seconds"] = m_uiReverb.decaySeconds();
      }
      obj["reverb"] = rev;
    }
  }

  return obj.toVariantMap();
}

// =========================================================================
// Phase 4: Export & Render Operations (Section 5.11 & 20.1)
// =========================================================================

std::atomic<bool> *
EngineController::renderNodeFlagPtr(const QString &nodeName) noexcept {
  if (nodeName == "PEQ" || nodeName == "Master PEQ")
    return &m_renderIncludePeq;
  if (nodeName == "GEQ" || nodeName == "Graphic EQ")
    return &m_renderIncludeGeq;
  if (nodeName == "Filter" || nodeName == "HPF / LPF")
    return &m_renderIncludeFilter;
  if (nodeName == "Compressor")
    return &m_renderIncludeCompressor;
  if (nodeName == "Reverb")
    return &m_renderIncludeReverb;
  if (nodeName == "Limiter" || nodeName == "Peak Limiter")
    return &m_renderIncludeLimiter;
  return nullptr;
}

const std::atomic<bool> *
EngineController::renderNodeFlagPtr(const QString &nodeName) const noexcept {
  if (nodeName == "PEQ" || nodeName == "Master PEQ")
    return &m_renderIncludePeq;
  if (nodeName == "GEQ" || nodeName == "Graphic EQ")
    return &m_renderIncludeGeq;
  if (nodeName == "Filter" || nodeName == "HPF / LPF")
    return &m_renderIncludeFilter;
  if (nodeName == "Compressor")
    return &m_renderIncludeCompressor;
  if (nodeName == "Reverb")
    return &m_renderIncludeReverb;
  if (nodeName == "Limiter" || nodeName == "Peak Limiter")
    return &m_renderIncludeLimiter;
  return nullptr;
}

void EngineController::setRenderNodeEnabled(const QString &nodeName,
                                            bool enabled) {
  if (auto *ptr = renderNodeFlagPtr(nodeName)) {
    ptr->store(enabled, std::memory_order_relaxed);
    emit renderStateChanged();
  }
}

bool EngineController::isRenderNodeEnabled(const QString &nodeName) const {
  if (const auto *ptr = renderNodeFlagPtr(nodeName)) {
    return ptr->load(std::memory_order_relaxed);
  }
  return false;
}

void EngineController::setSyncMasterDspToRender(bool sync) {
  m_syncMasterDspToRender.store(sync, std::memory_order_relaxed);
  if (sync) {
    syncMasterDspToRenderEngine();
  }
  emit renderStateChanged();
}

bool EngineController::syncMasterDspToRenderEnabled() const noexcept {
  return m_syncMasterDspToRender.load(std::memory_order_relaxed);
}

QVariantMap EngineController::getRenderDspSummary() const {
  const bool syncOn = m_syncMasterDspToRender.load(std::memory_order_relaxed);
  const bool globalByp = m_globalDspBypass.load(std::memory_order_relaxed);
  QStringList activeNodes;

  if (syncOn && !globalByp) {
    const bool peqOn = m_renderIncludePeq.load(std::memory_order_relaxed) &&
                       !m_peqBypassed.load(std::memory_order_relaxed) &&
                       !m_peqGlobalBypass.load(std::memory_order_relaxed);
    const bool geqOn = m_renderIncludeGeq.load(std::memory_order_relaxed) &&
                       !m_geqBypassed.load(std::memory_order_relaxed) &&
                       !m_geqGlobalBypass.load(std::memory_order_relaxed);
    const bool fltOn = m_renderIncludeFilter.load(std::memory_order_relaxed) &&
                       !m_filterBypassed.load(std::memory_order_relaxed);
    const bool hpfOn = fltOn && m_uiFilter.isHpfEnabled();
    const bool lpfOn = fltOn && m_uiFilter.isLpfEnabled();
    const bool compOn =
        m_renderIncludeCompressor.load(std::memory_order_relaxed) &&
        !m_compBypassed.load(std::memory_order_relaxed);
    const bool revOn = m_renderIncludeReverb.load(std::memory_order_relaxed) &&
                       !m_reverbBypassed.load(std::memory_order_relaxed);
    const bool limOn = m_renderIncludeLimiter.load(std::memory_order_relaxed) &&
                       !m_limiterBypassed.load(std::memory_order_relaxed);

    if (peqOn)
      activeNodes.append(QStringLiteral("PEQ"));
    if (geqOn)
      activeNodes.append(QStringLiteral("GEQ"));
    if (hpfOn) {
      activeNodes.append(
          QString("HPF %1Hz/%2dB")
              .arg(qRound(m_uiFilter.hpfFrequency()))
              .arg(HighLowPassFilter::slopeToDbPerOct(m_uiFilter.hpfSlope())));
    }
    if (lpfOn) {
      activeNodes.append(
          QString("LPF %1Hz/%2dB")
              .arg(qRound(m_uiFilter.lpfFrequency()))
              .arg(HighLowPassFilter::slopeToDbPerOct(m_uiFilter.lpfSlope())));
    }
    if (compOn)
      activeNodes.append(QStringLiteral("COMP"));
    if (revOn)
      activeNodes.append(QStringLiteral("REV"));
    if (limOn)
      activeNodes.append(QStringLiteral("LIM"));
  }

  QVariantMap out;
  out["syncEnabled"] = syncOn;
  out["globalBypass"] = globalByp;
  out["activeNodes"] = activeNodes;
  out["activeCount"] = activeNodes.size();
  return out;
}

QVariantMap EngineController::verifyRenderTapConsistency() {
  if (m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }
  const double sr = graphSampleRate() > 0.0 ? graphSampleRate() : 48000.0;
  constexpr size_t N = 512;
  std::vector<double> srcL(N), srcR(N);
  for (size_t i = 0; i < N; ++i) {
    const double t = static_cast<double>(i) / sr;
    srcL[i] = 0.25 * std::sin(2.0 * std::numbers::pi * 440.0 * t);
    srcR[i] = 0.25 * std::cos(2.0 * std::numbers::pi * 440.0 * t);
  }

  // 1. Offline RenderChain baseline
  engine::render::RenderDspSnapshot snap;
  {
    auto lock = m_renderEngine.lockTemplateChain();
    snap = m_renderEngine.templateChain().createSnapshot();
  }
  auto renderChainPtr = std::make_unique<engine::render::RenderChain>();
  renderChainPtr->applySnapshot(snap, sr);
  std::vector<double> rndL = srcL, rndR = srcR;
  renderChainPtr->process(rndL.data(), rndR.data(), N);

  // 2. Real cloned AudioPipeline Master Chain (honoring Global Bypass, skipping
  // External Insert per §6.6)
  std::vector<double> liveL = srcL, liveR = srcR;
  auto liveChain =
      m_pipeline ? m_pipeline->cloneMasterChainForVerification() : nullptr;
  bool usedRealPipelineClone = false;
  if (liveChain) {
    usedRealPipelineClone = true;
    const bool hasPendingControlUpdates =
        !m_pipeline->paramQueue().empty() ||
        m_pipeline->paramMailbox().pendingUpdatesCount() > 0;

    for (size_t i = 0; i < liveChain->nodeCount(); ++i) {
      auto *node = liveChain->node(i);
      if (!node)
        continue;
      if (auto *peq =
              dynamic_cast<engine::pipeline::ParametricEqNode *>(node)) {
        peq->reset();
        peq->setInputTrimDb(
            hasPendingControlUpdates
                ? m_dspInputTrimDb[static_cast<size_t>(
                                       engine::dsp::DspTrimTarget::Peq)]
                      .load(std::memory_order_relaxed)
                : peq->inputTrimDb(),
            true);
        peq->setOutputTrimDb(
            hasPendingControlUpdates
                ? m_dspOutputTrimDb[static_cast<size_t>(
                                        engine::dsp::DspTrimTarget::Peq)]
                      .load(std::memory_order_relaxed)
                : peq->outputTrimDb(),
            true);
        if (hasPendingControlUpdates) {
          peq->setBypassed(m_peqBypassed.load(std::memory_order_relaxed) ||
                           m_peqGlobalBypass.load(std::memory_order_relaxed));
          std::array<BiquadCoefficients, ParametricEQ::BANDS_PER_CHANNEL> lc{},
              rc{};
          std::array<bool, ParametricEQ::BANDS_PER_CHANNEL> le{}, re{};
          for (size_t b = 0; b < ParametricEQ::BANDS_PER_CHANNEL; ++b) {
            const auto &lb = m_uiPeq.leftBand(b);
            lc[b] = BiquadFilter::calculateCoefficients(
                lb.type, sr,
                std::clamp(lb.frequency, 10.0, std::min(24000.0, sr * 0.48)),
                std::clamp(lb.Q, 0.1, 20.0),
                std::clamp(lb.gainDb, -24.0, 24.0));
            le[b] = lb.enabled;
            const auto &rb = m_uiPeq.rightBand(b);
            rc[b] = BiquadFilter::calculateCoefficients(
                rb.type, sr,
                std::clamp(rb.frequency, 10.0, std::min(24000.0, sr * 0.48)),
                std::clamp(rb.Q, 0.1, 20.0),
                std::clamp(rb.gainDb, -24.0, 24.0));
            re[b] = rb.enabled;
          }
          peq->applyCoefficients(lc, rc, le, re, 0);
          peq->setPreampDb(m_uiPeq.preampDb(), true);
        } else {
          peq->setPreampDb(peq->dsp().preampDb(), true);
        }
      } else if (auto *geq =
                     dynamic_cast<engine::pipeline::GraphicEqNode *>(node)) {
        geq->reset();
        geq->setInputTrimDb(
            hasPendingControlUpdates
                ? m_dspInputTrimDb[static_cast<size_t>(
                                       engine::dsp::DspTrimTarget::Geq)]
                      .load(std::memory_order_relaxed)
                : geq->inputTrimDb(),
            true);
        geq->setOutputTrimDb(
            hasPendingControlUpdates
                ? m_dspOutputTrimDb[static_cast<size_t>(
                                        engine::dsp::DspTrimTarget::Geq)]
                      .load(std::memory_order_relaxed)
                : geq->outputTrimDb(),
            true);
        if (hasPendingControlUpdates) {
          geq->setBypassed(m_geqBypassed.load(std::memory_order_relaxed));
          const auto &p = m_pipeline->paramMailbox().currentParameters();
          geq->applyAllCoefficients(p.geqCoefficients, 0);
          geq->applyBandEnabled(p.geqBandEnabled);
        }
      } else if (auto *flt =
                     dynamic_cast<engine::pipeline::HighLowPassNode *>(node)) {
        flt->resetFilterStateOnly();
        flt->applyTrimDb(
            hasPendingControlUpdates
                ? m_dspInputTrimDb[static_cast<size_t>(
                                       engine::dsp::DspTrimTarget::Hpf)]
                      .load(std::memory_order_relaxed)
                : flt->dsp().hpfInputTrimDb(),
            hasPendingControlUpdates
                ? m_dspOutputTrimDb[static_cast<size_t>(
                                        engine::dsp::DspTrimTarget::Hpf)]
                      .load(std::memory_order_relaxed)
                : flt->dsp().hpfOutputTrimDb(),
            hasPendingControlUpdates
                ? m_dspInputTrimDb[static_cast<size_t>(
                                       engine::dsp::DspTrimTarget::Lpf)]
                      .load(std::memory_order_relaxed)
                : flt->dsp().lpfInputTrimDb(),
            hasPendingControlUpdates
                ? m_dspOutputTrimDb[static_cast<size_t>(
                                        engine::dsp::DspTrimTarget::Lpf)]
                      .load(std::memory_order_relaxed)
                : flt->dsp().lpfOutputTrimDb(),
            0);
        if (hasPendingControlUpdates) {
          flt->setBypassed(m_filterBypassed.load(std::memory_order_relaxed));
          const auto &p = m_pipeline->paramMailbox().currentParameters();
          flt->applyCoefficients(p.filterCoefficients, 0);
        }
      } else if (auto *comp =
                     dynamic_cast<engine::pipeline::CompressorNode *>(node)) {
        comp->reset();
        comp->setInputTrimDb(
            hasPendingControlUpdates
                ? m_dspInputTrimDb[static_cast<size_t>(
                                       engine::dsp::DspTrimTarget::Compressor)]
                      .load(std::memory_order_relaxed)
                : comp->inputTrimDb(),
            true);
        comp->setOutputTrimDb(
            hasPendingControlUpdates
                ? m_dspOutputTrimDb[static_cast<size_t>(
                                        engine::dsp::DspTrimTarget::Compressor)]
                      .load(std::memory_order_relaxed)
                : comp->outputTrimDb(),
            true);
        if (hasPendingControlUpdates) {
          comp->setBypassed(m_compBypassed.load(std::memory_order_relaxed));
          comp->prepareInstance(sr, m_uiComp.thresholdDb(), m_uiComp.ratio(),
                                m_uiComp.attackMs(), m_uiComp.releaseMs(),
                                m_uiComp.makeupGainDb(), m_uiComp.kneeDb(),
                                true);
        }
      } else if (auto *rev =
                     dynamic_cast<engine::pipeline::ReverbNode *>(node)) {
        rev->reset();
        rev->setInputTrimDb(
            hasPendingControlUpdates
                ? m_dspInputTrimDb[static_cast<size_t>(
                                       engine::dsp::DspTrimTarget::Reverb)]
                      .load(std::memory_order_relaxed)
                : rev->inputTrimDb(),
            true);
        rev->setOutputTrimDb(
            hasPendingControlUpdates
                ? m_dspOutputTrimDb[static_cast<size_t>(
                                        engine::dsp::DspTrimTarget::Reverb)]
                      .load(std::memory_order_relaxed)
                : rev->outputTrimDb(),
            true);
        if (hasPendingControlUpdates) {
          rev->setBypassed(m_reverbBypassed.load(std::memory_order_relaxed));
          rev->prepareInstance(
              sr, m_uiReverb.roomSize(), m_uiReverb.damping(),
              m_uiReverb.wetLevel(), m_uiReverb.predelayMs(),
              m_uiReverb.isTailPreserving(), true,
              m_reverbMaxTailRetentionSeconds.load(std::memory_order_relaxed),
              m_reverbMaxProcessingTimeMs.load(std::memory_order_relaxed),
              m_uiReverb.usesExplicitDecay() ? m_uiReverb.decaySeconds()
                                             : -1.0);
        }
      } else if (auto *lim =
                     dynamic_cast<engine::pipeline::PeakLimiterNode *>(node)) {
        lim->reset();
        lim->setInputTrimDb(
            hasPendingControlUpdates
                ? m_dspInputTrimDb[static_cast<size_t>(
                                       engine::dsp::DspTrimTarget::Limiter)]
                      .load(std::memory_order_relaxed)
                : lim->inputTrimDb(),
            true);
        lim->setOutputTrimDb(
            hasPendingControlUpdates
                ? m_dspOutputTrimDb[static_cast<size_t>(
                                        engine::dsp::DspTrimTarget::Limiter)]
                      .load(std::memory_order_relaxed)
                : lim->outputTrimDb(),
            true);
        if (hasPendingControlUpdates) {
          lim->setBypassed(m_limiterBypassed.load(std::memory_order_relaxed));
          lim->prepareInstance(sr, m_uiLimiter.ceilingDb(),
                               m_uiLimiter.releaseMs(),
                               m_uiLimiter.lookaheadMs(), true);
        }
      } else if (dynamic_cast<engine::insert::ExternalInsertNode *>(node) !=
                 nullptr) {
        // §6.6 External Insert is strictly excluded from offline render
        // equivalence; do NOT call ExternalInsertNode::setBypassed(true) as it
        // mutates shared m_bridge.
      }
    }

    if (!m_globalDspBypass.load(std::memory_order_relaxed)) {
      for (size_t idx = liveChain->nodeCount(); idx > 0; --idx) {
        if (dynamic_cast<engine::insert::ExternalInsertNode *>(
                liveChain->node(idx - 1)) != nullptr) {
          liveChain->removeNode(idx - 1);
        }
      }
      liveChain->setBypassed(false);
      liveChain->process(liveL.data(), liveR.data(), N);
    }
  } else {
    auto mirrorChainPtr = std::make_unique<engine::render::RenderChain>();
    auto &mirrorChain = *mirrorChainPtr;
    mirrorChain.configure(sr);
    mirrorChain.setEnabled(!m_globalDspBypass.load(std::memory_order_relaxed));
    mirrorChain.copyParametersFrom(m_uiPeq, m_uiGeq, m_uiFilter, m_uiComp,
                                   m_uiReverb, m_uiLimiter);
    mirrorChain.peq().setEnabled(
        !m_peqBypassed.load(std::memory_order_relaxed));
    mirrorChain.geq().setEnabled(
        !m_geqBypassed.load(std::memory_order_relaxed));
    const bool fltOn = !m_filterBypassed.load(std::memory_order_relaxed);
    mirrorChain.filter().setHpfEnabled(fltOn && m_uiFilter.isHpfEnabled());
    mirrorChain.filter().setLpfEnabled(fltOn && m_uiFilter.isLpfEnabled());
    mirrorChain.compressor().setEnabled(
        !m_compBypassed.load(std::memory_order_relaxed));
    mirrorChain.reverb().setEnabled(
        !m_reverbBypassed.load(std::memory_order_relaxed));
    mirrorChain.limiter().setEnabled(
        !m_limiterBypassed.load(std::memory_order_relaxed));
    mirrorChain.process(liveL.data(), liveR.data(), N);
  }

  double maxDiff = 0.0;
  if (!m_globalDspBypass.load(std::memory_order_relaxed)) {
    for (size_t i = 0; i < N; ++i) {
      maxDiff = std::max(maxDiff, std::abs(rndL[i] - liveL[i]));
      maxDiff = std::max(maxDiff, std::abs(rndR[i] - liveR[i]));
    }
  }

  // Verify Listening Correction has zero leakage through RenderMonitorPath
  engine::routing::OutputPathRouter router;
  router.setSampleRate(sr);
  for (size_t b = 0; b < ParametricEQ::BANDS_PER_CHANNEL; ++b) {
    router.listeningCorrection().setLeftBand(
        b, m_uiListeningCorrection.leftBand(b));
    router.listeningCorrection().setRightBand(
        b, m_uiListeningCorrection.rightBand(b));
  }
  router.setRenderMonitorVolume(1.0);
  router.setMode(engine::routing::OutputPathMode::RenderMonitorPath);
  std::vector<double> interleavedIn(N * 2), interleavedOut(N * 2);
  for (size_t i = 0; i < N; ++i) {
    interleavedIn[i * 2] = rndL[i];
    interleavedIn[i * 2 + 1] = rndR[i];
  }
  router.routeBlock(interleavedIn.data(), interleavedOut.data(), N);
  double leakage = 0.0;
  for (size_t i = 0; i < N * 2; ++i) {
    leakage = std::max(leakage, std::abs(interleavedIn[i] - interleavedOut[i]));
  }

  QVariantMap res;
  res["consistent"] = (maxDiff <= 1e-12 && leakage == 0.0);
  res["maxAbsDiff"] = maxDiff;
  res["listeningLeakage"] = leakage;
  res["globalDspBypass"] = m_globalDspBypass.load(std::memory_order_relaxed);
  res["usedRealPipelineClone"] = usedRealPipelineClone;
  res["externalInsertExcludedFromRender"] = snap.externalInsertWasActiveInLive;
  return res;
}

void EngineController::syncMasterDspToRenderEngine() {
  auto lock = m_renderEngine.lockTemplateChain();
  auto &tc = m_renderEngine.templateChain();
  tc.setEnabled(!m_globalDspBypass.load(std::memory_order_relaxed));
  tc.copyParametersFrom(m_uiPeq, m_uiGeq, m_uiFilter, m_uiComp, m_uiReverb,
                        m_uiLimiter);

  const bool peqOn = !m_peqBypassed.load(std::memory_order_relaxed) &&
                     !m_peqGlobalBypass.load(std::memory_order_relaxed);
  const bool geqOn = !m_geqBypassed.load(std::memory_order_relaxed) &&
                     !m_geqGlobalBypass.load(std::memory_order_relaxed);
  const bool fltOn = !m_filterBypassed.load(std::memory_order_relaxed);
  const bool compOn = !m_compBypassed.load(std::memory_order_relaxed);
  const bool revOn = !m_reverbBypassed.load(std::memory_order_relaxed);
  const bool limOn = !m_limiterBypassed.load(std::memory_order_relaxed);

  tc.peq().setEnabled(peqOn);
  tc.geq().setEnabled(geqOn);
  tc.filter().setHpfEnabled(fltOn && m_uiFilter.isHpfEnabled());
  tc.filter().setLpfEnabled(fltOn && m_uiFilter.isLpfEnabled());
  tc.compressor().setEnabled(compOn);
  tc.reverb().setEnabled(revOn);
  tc.limiter().setEnabled(limOn);

  std::array<double, 7> inTrims{}, outTrims{};
  for (size_t i = 0; i < 7; ++i) {
    inTrims[i] = m_dspInputTrimDb[i].load(std::memory_order_relaxed);
    outTrims[i] = m_dspOutputTrimDb[i].load(std::memory_order_relaxed);
  }
  tc.setTrims(inTrims, outTrims);
  tc.peq().setPreampDb(m_uiPeq.preampDb());

  const bool insertActive = !isExternalInsertBypassed();
  const std::string insertName =
      m_insertNode ? m_insertNode->bridge().config().clientName : std::string{};
  tc.setExternalInsertLiveStatus(insertActive, insertName);
}

QString EngineController::startTrackRender(const QString &deckId, int bitDepth,
                                           int rateMode, double customRate,
                                           bool applyDither, bool enableDsp,
                                           int outputFormat) {
  if (!m_deckManager || deckId.isEmpty())
    return QString();
  auto &wsMgr = engine::workspace::WorkspaceManager::instance();
  if (!wsMgr.hasOpenWorkspace()) {
    log::LogService::instance().log(
        "Render", "QueueTrackRender", "Failed",
        QStringLiteral("Render aborted: no dedicated workspace is currently "
                       "open (fail-closed)."),
        "Workspace", QString(),
        QStringLiteral("{\"stage\":\"workspace_check\"}"), QString(), QString(),
        log::ErrorCode::WorkspaceNotOpenFailClosed, 0.0);
    return QString();
  }

  char id = deckId.toUpper().at(0).toLatin1();
  auto *d = m_deckManager->deck(id);
  if (!d || d->trackInfo().path.empty()) {
    qWarning() << "EngineController: deck" << deckId
               << "has no track loaded for render.";
    return QString();
  }

  QString trackPath = QString::fromStdString(d->trackInfo().path);
  if (wsMgr.isPathBlockedByLockedWorkspace(trackPath)) {
    log::LogService::instance().log(
        "Render", "QueueTrackRender", "Failed",
        QString("Render blocked: source path resides in locked workspace (%1).")
            .arg(trackPath),
        "Track", trackPath,
        QStringLiteral("{\"stage\":\"workspace_lock_check\"}"), QString(),
        QString(), log::ErrorCode::WorkspaceLockedAccessDenied, 0.0);
    return QString();
  }

  m_renderEngine.setWorkspacePath(wsMgr.openWorkspacePath());
  const bool syncDsp = m_syncMasterDspToRender.load(std::memory_order_relaxed);
  if (syncDsp) {
    syncMasterDspToRenderEngine();
  }

  engine::render::RenderSettings settings;
  switch (outputFormat) {
  case 1:
    settings.outputFormat = engine::render::RenderOutputFormat::Flac;
    break;
  case 2:
    settings.outputFormat = engine::render::RenderOutputFormat::Alac;
    break;
  case 3:
    settings.outputFormat = engine::render::RenderOutputFormat::WavPack;
    break;
  default:
    settings.outputFormat = engine::render::RenderOutputFormat::Wav;
    break;
  }
  settings.bitDepth =
      (bitDepth == 0)
          ? engine::render::RenderBitDepth::Int16
          : ((bitDepth == 2) ? engine::render::RenderBitDepth::Float32
                             : engine::render::RenderBitDepth::Int24);
  settings.rateMode = (rateMode == 1)
                          ? engine::render::RenderSampleRateMode::Custom
                          : engine::render::RenderSampleRateMode::Original;
  settings.targetSampleRate = customRate > 0 ? customRate : 48000.0;
  settings.applyDither =
      applyDither &&
      (settings.bitDepth != engine::render::RenderBitDepth::Float32);
  // When SYNC MASTER DSP -> RENDER is OFF, render strictly dry instead of using
  // a hidden stale template snapshot so UI state and Render output never
  // diverge.
  settings.enableMasterDsp = enableDsp && syncDsp;
  settings.includePeq = m_renderIncludePeq.load(std::memory_order_relaxed);
  settings.includeGeq = m_renderIncludeGeq.load(std::memory_order_relaxed);
  settings.includeFilter =
      m_renderIncludeFilter.load(std::memory_order_relaxed);
  settings.includeCompressor =
      m_renderIncludeCompressor.load(std::memory_order_relaxed);
  settings.includeReverb =
      m_renderIncludeReverb.load(std::memory_order_relaxed);
  settings.includeLimiter =
      m_renderIncludeLimiter.load(std::memory_order_relaxed);

  const auto postSyncSnap = m_renderEngine.captureTemplateSnapshot();
  QString taskId = m_renderEngine.enqueueTrackRender(trackPath, settings);

  if (!taskId.isEmpty()) {
    const bool peqEffOn = !m_peqBypassed.load(std::memory_order_relaxed) &&
                          !m_peqGlobalBypass.load(std::memory_order_relaxed);
    QJsonObject qDet;
    qDet.insert(QStringLiteral("task_id"), taskId);
    qDet.insert(QStringLiteral("deck"), deckId);
    qDet.insert(QStringLiteral("output_format"),
                engine::render::RenderFormatConverter::extensionForFormat(
                    settings.outputFormat));
    qDet.insert(QStringLiteral("bit_depth"),
                static_cast<int>(settings.bitDepth));
    qDet.insert(QStringLiteral("rate_mode"),
                static_cast<int>(settings.rateMode));
    qDet.insert(QStringLiteral("apply_dither"), settings.applyDither);
    qDet.insert(QStringLiteral("enable_master_dsp"), settings.enableMasterDsp);
    qDet.insert(QStringLiteral("sync_master_dsp"), syncDsp);
    qDet.insert(QStringLiteral("include_peq"), settings.includePeq);
    qDet.insert(QStringLiteral("peq_bypassed"),
                m_peqBypassed.load(std::memory_order_relaxed));
    qDet.insert(QStringLiteral("peq_global_bypass"),
                m_peqGlobalBypass.load(std::memory_order_relaxed));
    qDet.insert(QStringLiteral("global_dsp_bypass"),
                m_globalDspBypass.load(std::memory_order_relaxed));
    qDet.insert(
        QStringLiteral("ui_peq"),
        engine::render::RenderEngine::buildPeqDigest(m_uiPeq, peqEffOn));
    qDet.insert(QStringLiteral("template_peq"),
                engine::render::RenderEngine::buildPeqDigest(postSyncSnap));
    log::LogService::instance().log(
        "Render", "QueueTrackRender", "Success",
        QString("Enqueued Track Render for %1 into workspace [Task: %2]")
            .arg(trackPath, taskId),
        "Track", trackPath,
        QString::fromUtf8(QJsonDocument(qDet).toJson(QJsonDocument::Compact)));
    emit renderStateChanged();
  }
  return taskId;
}

QString EngineController::startAlbumRender(const QString &folderPath,
                                           int bitDepth, int rateMode,
                                           double customRate, bool applyDither,
                                           bool enableDsp, int outputFormat) {
  if (folderPath.isEmpty())
    return QString();
  auto &wsMgr = engine::workspace::WorkspaceManager::instance();
  if (!wsMgr.hasOpenWorkspace()) {
    log::LogService::instance().log(
        "Render", "QueueAlbumRender", "Failed",
        QStringLiteral("Album render aborted: no dedicated workspace is "
                       "currently open (fail-closed)."),
        "Workspace", QString(),
        QStringLiteral("{\"stage\":\"workspace_check\"}"), QString(), QString(),
        log::ErrorCode::WorkspaceNotOpenFailClosed, 0.0);
    return QString();
  }
  if (wsMgr.isPathBlockedByLockedWorkspace(folderPath)) {
    log::LogService::instance().log(
        "Render", "QueueAlbumRender", "Failed",
        QString(
            "Album render blocked: folder resides in locked workspace (%1).")
            .arg(folderPath),
        "Folder", folderPath,
        QStringLiteral("{\"stage\":\"workspace_lock_check\"}"), QString(),
        QString(), log::ErrorCode::WorkspaceLockedAccessDenied, 0.0);
    return QString();
  }

  m_renderEngine.setWorkspacePath(wsMgr.openWorkspacePath());
  const bool syncDsp = m_syncMasterDspToRender.load(std::memory_order_relaxed);
  if (syncDsp) {
    syncMasterDspToRenderEngine();
  }

  engine::render::RenderSettings settings;
  switch (outputFormat) {
  case 1:
    settings.outputFormat = engine::render::RenderOutputFormat::Flac;
    break;
  case 2:
    settings.outputFormat = engine::render::RenderOutputFormat::Alac;
    break;
  case 3:
    settings.outputFormat = engine::render::RenderOutputFormat::WavPack;
    break;
  default:
    settings.outputFormat = engine::render::RenderOutputFormat::Wav;
    break;
  }
  settings.bitDepth =
      (bitDepth == 0)
          ? engine::render::RenderBitDepth::Int16
          : ((bitDepth == 2) ? engine::render::RenderBitDepth::Float32
                             : engine::render::RenderBitDepth::Int24);
  settings.rateMode = (rateMode == 1)
                          ? engine::render::RenderSampleRateMode::Custom
                          : engine::render::RenderSampleRateMode::Original;
  settings.targetSampleRate = customRate > 0 ? customRate : 48000.0;
  settings.applyDither =
      applyDither &&
      (settings.bitDepth != engine::render::RenderBitDepth::Float32);
  // When SYNC MASTER DSP -> RENDER is OFF, render strictly dry instead of using
  // a hidden stale template snapshot so UI state and Render output never
  // diverge.
  settings.enableMasterDsp = enableDsp && syncDsp;
  settings.includePeq = m_renderIncludePeq.load(std::memory_order_relaxed);
  settings.includeGeq = m_renderIncludeGeq.load(std::memory_order_relaxed);
  settings.includeFilter =
      m_renderIncludeFilter.load(std::memory_order_relaxed);
  settings.includeCompressor =
      m_renderIncludeCompressor.load(std::memory_order_relaxed);
  settings.includeReverb =
      m_renderIncludeReverb.load(std::memory_order_relaxed);
  settings.includeLimiter =
      m_renderIncludeLimiter.load(std::memory_order_relaxed);

  const auto postSyncSnap = m_renderEngine.captureTemplateSnapshot();
  QStringList excludedFiles;
  QString taskId =
      m_renderEngine.enqueueAlbumRender(folderPath, settings, &excludedFiles);

  if (!taskId.isEmpty()) {
    const bool peqEffOn = !m_peqBypassed.load(std::memory_order_relaxed) &&
                          !m_peqGlobalBypass.load(std::memory_order_relaxed);
    QJsonObject qDet;
    qDet.insert(QStringLiteral("task_id"), taskId);
    qDet.insert(QStringLiteral("output_format"),
                engine::render::RenderFormatConverter::extensionForFormat(
                    settings.outputFormat));
    qDet.insert(QStringLiteral("bit_depth"),
                static_cast<int>(settings.bitDepth));
    qDet.insert(QStringLiteral("rate_mode"),
                static_cast<int>(settings.rateMode));
    qDet.insert(QStringLiteral("apply_dither"), settings.applyDither);
    qDet.insert(QStringLiteral("enable_master_dsp"), settings.enableMasterDsp);
    qDet.insert(QStringLiteral("sync_master_dsp"), syncDsp);
    qDet.insert(QStringLiteral("include_peq"), settings.includePeq);
    qDet.insert(QStringLiteral("peq_bypassed"),
                m_peqBypassed.load(std::memory_order_relaxed));
    qDet.insert(QStringLiteral("peq_global_bypass"),
                m_peqGlobalBypass.load(std::memory_order_relaxed));
    qDet.insert(QStringLiteral("global_dsp_bypass"),
                m_globalDspBypass.load(std::memory_order_relaxed));
    qDet.insert(
        QStringLiteral("ui_peq"),
        engine::render::RenderEngine::buildPeqDigest(m_uiPeq, peqEffOn));
    qDet.insert(QStringLiteral("template_peq"),
                engine::render::RenderEngine::buildPeqDigest(postSyncSnap));
    qDet.insert(QStringLiteral("excluded_unsupported_count"),
                excludedFiles.size());
    if (!excludedFiles.isEmpty()) {
      qDet.insert(QStringLiteral("excluded_unsupported_files"),
                  engine::render::RenderEngine::buildExcludedUnsupportedJson(
                      excludedFiles));
    }
    log::LogService::instance().log(
        "Render", "QueueAlbumRender", "Success",
        QString("Enqueued Album Render for %1 [Task: %2]")
            .arg(folderPath, taskId),
        "Folder", folderPath,
        QString::fromUtf8(QJsonDocument(qDet).toJson(QJsonDocument::Compact)));
    emit renderStateChanged();
  } else {
    emit renderStateChanged();
  }
  return taskId;
}

void EngineController::cancelRender() {
  m_renderEngine.cancelCurrentRender();
  log::LogService::instance().log(
      "Render", "CancelRender", "Info",
      "Cancellation requested for active render task.", "RenderEngine",
      "Queue");
  emit renderStateChanged();
}

void EngineController::cancelAllRenders() {
  m_renderEngine.cancelAllRenders();
  log::LogService::instance().log(
      "Render", "CancelAllRenders", "Info",
      "Cancellation requested for active render task and all queued tasks.",
      "RenderEngine", "Queue");
  emit renderStateChanged();
}

void EngineController::resetRenderStatus() {
  if (m_renderEngine.isIdle()) {
    m_renderEngine.resetTaskInfo();
    emit renderStateChanged();
  }
}

void EngineController::setRenderMonitorVolume(double volume) {
  if (!m_pipeline)
    return;
  double clamped = std::clamp(volume, 0.0, 2.0);
  double prev = m_pipeline->renderMonitorVolume();
  if (std::abs(prev - clamped) > 1e-6) {
    m_pipeline->setRenderMonitorVolume(clamped);
    emit renderMonitorVolumeChanged(clamped);
    emit diagnosticsChanged();
  }
}

void EngineController::setListeningVolume(double volume) {
  if (!m_pipeline)
    return;
  double clamped = std::clamp(volume, 0.0, 2.0);
  double prev = m_pipeline->listeningVolume();
  if (std::abs(prev - clamped) > 1e-6) {
    m_pipeline->setListeningVolume(clamped);
    emit listeningVolumeChanged(clamped);
    emit diagnosticsChanged();
  }
}

void EngineController::setRenderMonitorMuted(bool muted) {
  if (!m_pipeline)
    return;
  if (m_pipeline->renderMonitorMuted() != muted) {
    m_pipeline->setRenderMonitorMuted(muted);
    emit renderMonitorMutedChanged(muted);
    emit diagnosticsChanged();
  }
}

void EngineController::setListeningMuted(bool muted) {
  if (!m_pipeline)
    return;
  if (m_pipeline->listeningMuted() != muted) {
    m_pipeline->setListeningMuted(muted);
    emit listeningMutedChanged(muted);
    emit diagnosticsChanged();
  }
}

bool EngineController::auditionRenderedFile(const QString &targetDeckId,
                                            const QString &filePath,
                                            bool switchToRenderMonitor) {
  if (!QFile::exists(filePath)) {
    QJsonObject det;
    det.insert(QStringLiteral("path"), filePath);
    det.insert(QStringLiteral("stage"), QStringLiteral("file_exists_check"));
    log::LogService::instance().log(
        "Render", "Audition", "Failed",
        QString("Failed to audition rendered file '%1': file does not exist.")
            .arg(filePath),
        "RenderAudition", filePath,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
        QString(), QString(), log::ErrorCode::RenderAuditionFailed, 0.0);
    return false;
  }

  // 1. Load track into target deck
  bool loaded = loadTrack(targetDeckId, filePath);
  if (!loaded) {
    QJsonObject det;
    det.insert(QStringLiteral("path"), filePath);
    det.insert(QStringLiteral("deck"), targetDeckId);
    det.insert(QStringLiteral("stage"), QStringLiteral("load_track"));
    log::LogService::instance().log(
        "Render", "Audition", "Failed",
        QString("Failed to audition rendered file '%1' on Deck %2 (deck may be "
                "locked or format unsupported).")
            .arg(filePath, targetDeckId),
        "RenderAudition", filePath,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
        QString(), QString(), log::ErrorCode::RenderAuditionFailed, 0.0);
    return false;
  }

  // 2. Select deck and optionally switch to Render Monitor Path
  // (Section 5.11.5)
  switchDeck(targetDeckId, 0);
  if (switchToRenderMonitor) {
    setOutputRoutingMode(1); // 1 = RenderMonitorPath
  }

  const bool isPureMonitor =
      (m_outputRoutingMode.load(std::memory_order_relaxed) == 1);
  log::LogService::instance().log(
      "Render", "Audition", isPureMonitor ? "Success" : "Warning",
      isPureMonitor
          ? QString("Auditioning rendered file '%1' on Deck %2 (Render Monitor "
                    "Path engaged).")
                .arg(filePath, targetDeckId)
          : QString("Auditioning rendered file '%1' on Deck %2 via Listening "
                    "Path (WARNING: Listening Correction is applied).")
                .arg(filePath, targetDeckId),
      "RenderAudition", filePath);

  return true;
}

QVariantMap EngineController::getRenderStatus() const {
  QVariantMap map;
  auto task = m_renderEngine.currentTaskInfo();

  map["isIdle"] = m_renderEngine.isIdle();
  map["isRendering"] = m_renderEngine.isRendering();
  map["workerState"] = static_cast<int>(m_renderEngine.workerState());
  map["workerStateText"] = renderWorkerStateText();
  map["taskId"] = task.taskId;
  map["type"] =
      (task.type == engine::render::RenderType::Album) ? "Album" : "Track";
  map["status"] = static_cast<int>(task.status);
  map["statusText"] = renderStatusText();
  map["progress"] = task.progress;
  map["currentTrackIndex"] =
      (task.totalTracks > 0) ? (task.currentTrackIndex + 1) : 0;
  map["totalTracks"] = task.totalTracks;
  map["currentTrackName"] = task.currentTrackName;
  map["serial"] = task.serial;
  map["finalOutputDir"] = task.finalOutputDir;
  map["errorMessage"] = task.errorMessage;
  map["warningMessage"] = task.warningMessage;
  map["excludedUnsupportedFiles"] = task.excludedUnsupportedFiles;
  map["excludedUnsupportedCount"] = task.excludedUnsupportedFiles.size();
  map["queuedTasksCount"] = m_renderEngine.queuedTasksCount();
  map["trackResults"] = task.trackResults;
  map["renderedFiles"] = task.renderedFiles;
  map["rollbackPerformed"] = task.rollbackPerformed;
  map["rollbackSucceeded"] = task.rollbackSucceeded;

  return map;
}

QString EngineController::defaultSessionStatePath() const {
  QString xdgState = qEnvironmentVariable("XDG_STATE_HOME");
  if (xdgState.isEmpty()) {
    xdgState = QDir::homePath() + QStringLiteral("/.local/state");
  }
  return xdgState + QStringLiteral("/desk32/session_state.json");
}

bool EngineController::saveSessionState(const QString &filePath) const {
  const QString targetPath =
      filePath.isEmpty() ? defaultSessionStatePath() : filePath;
  QDir().mkpath(QFileInfo(targetPath).absolutePath());

  QJsonObject root;
  root["format_version"] = 1;
  root["saved_utc"] = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
  root["workspace_path"] =
      engine::workspace::WorkspaceManager::instance().openWorkspacePath();
  root["active_deck"] = activeDeckId();
  root["switching_mode"] = switchingMode();
  root["global_dsp_bypass"] = globalDspBypass();
  root["master_gain_l"] = masterGainL();
  root["master_gain_r"] = masterGainR();
  root["master_balance"] = masterBalance();
  root["master_mute"] = isMasterMute();
  root["master_mute_l"] = isMasterMuteL();
  root["master_mute_r"] = isMasterMuteR();
  root["monitor_dim"] = isMonitorDimEnabled();

  auto *nonConstThis = const_cast<EngineController *>(this);
  root["master_dsp"] =
      QJsonObject::fromVariantMap(nonConstThis->captureCurrentStateAsPreset(
          engine::preset::PresetCategories::MasterDsp));
  root["listening_correction"] =
      QJsonObject::fromVariantMap(nonConstThis->captureCurrentStateAsPreset(
          engine::preset::PresetCategories::ListeningCorrection));
  root["external_insert"] =
      QJsonObject::fromVariantMap(nonConstThis->captureCurrentStateAsPreset(
          engine::preset::PresetCategories::ExternalInsert));
  root["audio_device"] =
      QJsonObject::fromVariantMap(nonConstThis->captureCurrentStateAsPreset(
          engine::preset::PresetCategories::AudioDevice));

  QJsonObject renderNodes;
  renderNodes["sync_master_dsp"] =
      m_syncMasterDspToRender.load(std::memory_order_relaxed);
  renderNodes["PEQ"] = m_renderIncludePeq.load(std::memory_order_relaxed);
  renderNodes["GEQ"] = m_renderIncludeGeq.load(std::memory_order_relaxed);
  renderNodes["Filter"] = m_renderIncludeFilter.load(std::memory_order_relaxed);
  renderNodes["Compressor"] =
      m_renderIncludeCompressor.load(std::memory_order_relaxed);
  renderNodes["Reverb"] = m_renderIncludeReverb.load(std::memory_order_relaxed);
  renderNodes["Limiter"] =
      m_renderIncludeLimiter.load(std::memory_order_relaxed);
  root["render_nodes"] = renderNodes;

  QJsonArray decksArr;
  if (m_deckManager) {
    for (char cid : {'A', 'B', 'C', 'D'}) {
      if (const auto *d = m_deckManager->deck(cid)) {
        const bool hasTrack = d->isOpen() && !d->trackInfo().path.empty();
        const bool hasNonDefaultTrim = std::abs(d->levelMatchGainDb()) > 1e-6;
        if (!hasTrack && !hasNonDefaultTrim && !d->isLocked() &&
            d->offsetFrames() == 0) {
          continue;
        }
        QJsonObject dobj;
        dobj["deck"] = QString(cid);
        dobj["path"] =
            hasTrack ? QString::fromStdString(d->trackInfo().path) : QString();
        dobj["frame"] = hasTrack ? static_cast<qint64>(d->playhead()) : 0;
        dobj["level_match_db"] = d->levelMatchGainDb();
        dobj["offset_frames"] = static_cast<qint64>(d->offsetFrames());
        dobj["locked"] = d->isLocked();
        dobj["folder_mode"] = hasTrack && d->folderSession().isActive();
        dobj["folder_path"] =
            hasTrack ? QString::fromStdString(d->folderSession().folderPath())
                     : QString();
        decksArr.append(dobj);
      }
    }
  }
  root["decks"] = decksArr;

  const QByteArray payload =
      QJsonDocument(root).toJson(QJsonDocument::Indented);
  const QString dirPath = QFileInfo(targetPath).absolutePath();
  const QString tmpPath =
      dirPath + QStringLiteral("/.session_state.json.tmp.%1")
                    .arg(QUuid::createUuid().toString(QUuid::Id128).left(12));
  const QByteArray tmpEnc = QFile::encodeName(tmpPath);
  const int fd =
      ::open(tmpEnc.constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
  if (fd < 0) {
    return false;
  }
  qsizetype writtenTotal = 0;
  bool writeOk = true;
  while (writtenTotal < payload.size()) {
    const ssize_t w =
        ::write(fd, payload.constData() + writtenTotal,
                static_cast<size_t>(payload.size() - writtenTotal));
    if (w < 0) {
      if (errno == EINTR)
        continue;
      writeOk = false;
      break;
    }
    writtenTotal += w;
  }
  if (writeOk && ::fsync(fd) != 0) {
    writeOk = false;
  }
  if (::close(fd) != 0) {
    writeOk = false;
  }
  if (!writeOk) {
    QFile::remove(tmpPath);
    return false;
  }
  std::error_code ec;
  std::filesystem::rename(tmpEnc.constData(),
                          QFile::encodeName(targetPath).constData(), ec);
  if (ec) {
    QFile::remove(tmpPath);
    return false;
  }
  return true;
}

bool EngineController::restoreSessionState(const QString &filePath) {
  const QString targetPath =
      filePath.isEmpty() ? defaultSessionStatePath() : filePath;
  QFile f(targetPath);
  if (!f.exists() || !f.open(QIODevice::ReadOnly)) {
    return false;
  }
  QJsonParseError err{};
  const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
  f.close();
  if (err.error != QJsonParseError::NoError || !doc.isObject()) {
    return false;
  }

  const QJsonObject root = doc.object();
  if (root.contains("audio_device")) {
    applyAudioDeviceJson(root["audio_device"].toObject());
  }
  if (root.contains("render_nodes")) {
    const QJsonObject rn = root["render_nodes"].toObject();
    m_syncMasterDspToRender.store(rn["sync_master_dsp"].toBool(true),
                                  std::memory_order_relaxed);
    setRenderNodeEnabled("PEQ", rn["PEQ"].toBool(true));
    setRenderNodeEnabled("GEQ", rn["GEQ"].toBool(true));
    setRenderNodeEnabled("Filter", rn["Filter"].toBool(true));
    setRenderNodeEnabled("Compressor", rn["Compressor"].toBool(true));
    setRenderNodeEnabled("Reverb", rn["Reverb"].toBool(true));
    setRenderNodeEnabled("Limiter", rn["Limiter"].toBool(true));
  }
  if (root.contains("master_dsp")) {
    applyMasterDspJson(root["master_dsp"].toObject());
  }
  if (root.contains("listening_correction")) {
    const QJsonObject lc = root["listening_correction"].toObject();
    applyListeningCorrectionJson(lc, lc["preset_name"].toString());
  }
  if (root.contains("external_insert")) {
    applyExternalInsertJson(root["external_insert"].toObject());
  }
  if (root.contains("global_dsp_bypass")) {
    setGlobalDspBypass(root["global_dsp_bypass"].toBool(false));
  }
  if (m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }
  emit renderStateChanged();
  if (root.contains("switching_mode")) {
    setSwitchingMode(root["switching_mode"].toInt(0));
  }
  if (root.contains("master_gain_l")) {
    setMasterGainL(root["master_gain_l"].toDouble(1.0));
  }
  if (root.contains("master_gain_r")) {
    setMasterGainR(root["master_gain_r"].toDouble(1.0));
  }
  if (root.contains("master_balance")) {
    setMasterBalance(root["master_balance"].toDouble(0.0));
  }
  if (root.contains("master_mute")) {
    setMasterMute(root["master_mute"].toBool(false));
  }
  if (root.contains("master_mute_l")) {
    setMasterMuteL(root["master_mute_l"].toBool(false));
  }
  if (root.contains("master_mute_r")) {
    setMasterMuteR(root["master_mute_r"].toBool(false));
  }
  if (root.contains("monitor_dim")) {
    setMonitorDimEnabled(root["monitor_dim"].toBool(false));
  }

  const QJsonArray decksArr = root["decks"].toArray();
  for (const QJsonValue &dv : decksArr) {
    if (!dv.isObject())
      continue;
    const QJsonObject dobj = dv.toObject();
    const QString dId = dobj["deck"].toString();
    if (dId.isEmpty())
      continue;
    const QString path = dobj["path"].toString();
    if (!path.isEmpty() && QFileInfo::exists(path)) {
      if (loadTrack(dId, path)) {
        if (dobj["folder_mode"].toBool(false)) {
          startFolderSessionFromDeck(dId);
        }
        const qint64 frame = dobj["frame"].toInteger(0);
        if (frame > 0) {
          seek(dId, frame);
        }
      }
    }
    setDeckLevelMatchDb(dId, dobj["level_match_db"].toDouble(0.0));
    setDeckOffsetFrames(dId, dobj["offset_frames"].toInteger(0));
    setDeckLocked(dId, dobj["locked"].toBool(false));
  }
  const QString activeD = root["active_deck"].toString();
  if (!activeD.isEmpty()) {
    switchDeck(activeD, switchingMode());
  }

  emit diagnosticsChanged();
  return true;
}

QVariantMap EngineController::getDeckWaveformPeaks(const QString &deckId,
                                                   int targetBins) const {
  QVariantMap out;
  out["ready"] = false;
  out["extracting"] = false;
  out["bucketCount"] = 0;

  if (!m_deckManager || !m_waveformExtractor || deckId.isEmpty()) {
    return out;
  }
  const char id = deckId.toUpper().at(0).toLatin1();
  const auto *d = m_deckManager->deck(id);
  if (!d || !d->isOpen() || d->trackInfo().path.empty()) {
    return out;
  }

  const std::string &path = d->trackInfo().path;
  out["extracting"] = m_waveformExtractor->isExtracting(path);

  engine::audio::WaveformData data;
  if (!m_waveformExtractor->getWaveform(path, data) || !data.valid ||
      data.bucketCount == 0) {
    return out;
  }

  const int bins =
      std::clamp(targetBins, 32, static_cast<int>(data.bucketCount));
  QVariantList minL, maxL, minR, maxR, rmsL, rmsR;
  minL.reserve(bins);
  maxL.reserve(bins);
  minR.reserve(bins);
  maxR.reserve(bins);
  rmsL.reserve(bins);
  rmsR.reserve(bins);

  const size_t srcN = data.bucketCount;
  const bool hasRms = (data.rmsL.size() == srcN && data.rmsR.size() == srcN);
  for (int i = 0; i < bins; ++i) {
    const size_t s0 =
        (static_cast<size_t>(i) * srcN) / static_cast<size_t>(bins);
    const size_t s1 = std::max(s0 + 1, (static_cast<size_t>(i + 1) * srcN) /
                                           static_cast<size_t>(bins));
    float mnL = 1.0f, mxL = -1.0f, mnR = 1.0f, mxR = -1.0f;
    double sqL = 0.0, sqR = 0.0;
    size_t cnt = 0;
    for (size_t s = s0; s < s1 && s < srcN; ++s) {
      mnL = std::min(mnL, data.minL[s]);
      mxL = std::max(mxL, data.maxL[s]);
      mnR = std::min(mnR, data.minR[s]);
      mxR = std::max(mxR, data.maxR[s]);
      if (hasRms) {
        sqL += static_cast<double>(data.rmsL[s]) *
               static_cast<double>(data.rmsL[s]);
        sqR += static_cast<double>(data.rmsR[s]) *
               static_cast<double>(data.rmsR[s]);
      }
      ++cnt;
    }
    minL.append(static_cast<double>(mnL));
    maxL.append(static_cast<double>(mxL));
    minR.append(static_cast<double>(mnR));
    maxR.append(static_cast<double>(mxR));
    if (hasRms && cnt > 0) {
      rmsL.append(std::sqrt(sqL / static_cast<double>(cnt)));
      rmsR.append(std::sqrt(sqR / static_cast<double>(cnt)));
    } else {
      rmsL.append(0.35 * std::max(std::abs(mnL), std::abs(mxL)));
      rmsR.append(0.35 * std::max(std::abs(mnR), std::abs(mxR)));
    }
  }

  out["ready"] = true;
  out["extracting"] = false;
  out["bucketCount"] = bins;
  out["sampleRate"] = data.sampleRate;
  out["totalFrames"] = static_cast<qint64>(data.totalFrames);
  out["minL"] = minL;
  out["maxL"] = maxL;
  out["minR"] = minR;
  out["maxR"] = maxR;
  out["rmsL"] = rmsL;
  out["rmsR"] = rmsR;
  out["hasLufs"] = data.hasLufs;
  out["integratedLufs"] = data.integratedLufs;
  return out;
}

bool EngineController::isDeckWaveformExtracting(const QString &deckId) const {
  if (!m_deckManager || !m_waveformExtractor || deckId.isEmpty())
    return false;
  const char id = deckId.toUpper().at(0).toLatin1();
  const auto *d = m_deckManager->deck(id);
  if (!d || !d->isOpen() || d->trackInfo().path.empty())
    return false;
  return m_waveformExtractor->isExtracting(d->trackInfo().path);
}

void EngineController::requestDeckWaveform(const QString &deckId) {
  if (!m_deckManager || !m_waveformExtractor || deckId.isEmpty())
    return;
  const char id = deckId.toUpper().at(0).toLatin1();
  const auto *d = m_deckManager->deck(id);
  if (d && d->isOpen() && !d->trackInfo().path.empty()) {
    m_waveformExtractor->requestWaveform(d->trackInfo().path);
  }
}

QString EngineController::waveformCachePath() const {
  return QString::fromStdString(
      engine::audio::WaveformExtractor::cacheDirectoryPath());
}

qint64 EngineController::waveformCacheSizeBytes() const {
  return m_waveformExtractor
             ? static_cast<qint64>(m_waveformExtractor->diskCacheSizeBytes())
             : 0;
}

int EngineController::waveformCacheFileCount() const {
  return m_waveformExtractor
             ? static_cast<int>(m_waveformExtractor->diskCacheFileCount())
             : 0;
}

bool EngineController::clearWaveformCache() {
  if (!m_waveformExtractor)
    return false;
  const bool ok = m_waveformExtractor->clearDiskCache();
  emit waveformCacheChanged();
  log::LogService::instance().log(
      QStringLiteral("Settings"), QStringLiteral("ClearWaveformCache"),
      ok ? QStringLiteral("Success") : QStringLiteral("Warning"),
      QStringLiteral("Cleared disk waveform cache."), QStringLiteral("Cache"),
      waveformCachePath());
  return ok;
}

QVariantList EngineController::getSpectrumBins(int channelMode, int numBins,
                                               bool autoPreferRight) {
  constexpr size_t FFT_N = 2048;
  const int bins = std::clamp(numBins, 16, 512);
  QVariantList result;
  result.reserve(bins);

  if (!m_pipeline) {
    for (int i = 0; i < bins; ++i)
      result.append(-90.0);
    return result;
  }

  // Channel focus selection: 0 = L+R, 1 = L, 2 = R, 3 = AUTO (tracks active PEQ
  // edit channel or L+R)
  const int effectiveCh =
      (channelMode == 3) ? (autoPreferRight ? 2 : 0) : channelMode;

  if (!m_directModeEnabled.load(std::memory_order_acquire)) {
    const bool muteAll = m_masterMute.load(std::memory_order_relaxed);
    const bool muteL = muteAll || m_masterMuteL.load(std::memory_order_relaxed);
    const bool muteR = muteAll || m_masterMuteR.load(std::memory_order_relaxed);
    const bool pathMuted =
        (m_outputRoutingMode.load(std::memory_order_relaxed) == 1)
            ? m_pipeline->renderMonitorMuted()
            : m_pipeline->listeningMuted();
    const bool channelMuted =
        pathMuted || muteAll || (effectiveCh == 1 && muteL) ||
        (effectiveCh == 2 && muteR) || (effectiveCh == 0 && muteL && muteR);
    if (channelMuted) {
      for (int i = 0; i < bins; ++i)
        result.append(-90.0);
      return result;
    }
  }

  std::array<double, FFT_N> ringL{};
  std::array<double, FFT_N> ringR{};
  uint64_t writePos = 0;
  if (!m_pipeline->readLatestMonitorSamples(ringL.data(), ringR.data(), FFT_N,
                                            writePos)) {
    for (int i = 0; i < bins; ++i)
      result.append(-90.0);
    return result;
  }

  if (writePos == m_lastSpectrumWritePos) {
    if (++m_spectrumStaleCount > 3) {
      for (int i = 0; i < bins; ++i)
        result.append(-90.0);
      return result;
    }
  } else {
    m_lastSpectrumWritePos = writePos;
    m_spectrumStaleCount = 0;
  }

  std::vector<std::complex<double>> fft(FFT_N);
  constexpr double TWO_PI = 6.28318530717958647692;
  for (size_t i = 0; i < FFT_N; ++i) {
    double s = 0.0;
    if (effectiveCh == 1) {
      s = ringL[i];
    } else if (effectiveCh == 2) {
      s = ringR[i];
    } else {
      s = 0.5 * (ringL[i] + ringR[i]);
    }
    const double win = 0.5 * (1.0 - std::cos(TWO_PI * static_cast<double>(i) /
                                             static_cast<double>(FFT_N - 1)));
    fft[i] = std::complex<double>(s * win, 0.0);
  }

  // In-place radix-2 Cooley-Tukey FFT
  for (size_t i = 1, j = 0; i < FFT_N; ++i) {
    size_t bit = FFT_N >> 1;
    for (; j & bit; bit >>= 1) {
      j ^= bit;
    }
    j ^= bit;
    if (i < j) {
      std::swap(fft[i], fft[j]);
    }
  }
  for (size_t len = 2; len <= FFT_N; len <<= 1) {
    const double ang = -TWO_PI / static_cast<double>(len);
    const std::complex<double> wlen(std::cos(ang), std::sin(ang));
    for (size_t i = 0; i < FFT_N; i += len) {
      std::complex<double> w(1.0, 0.0);
      for (size_t j = 0; j < len / 2; ++j) {
        const std::complex<double> u = fft[i + j];
        const std::complex<double> v = fft[i + j + len / 2] * w;
        fft[i + j] = u + v;
        fft[i + j + len / 2] = u - v;
        w *= wlen;
      }
    }
  }

  const double sr = std::max(8000.0, graphSampleRate());
  const double invScale = 4.0 / static_cast<double>(FFT_N);
  const size_t halfN = FFT_N / 2;

  std::array<double, FFT_N / 2 + 1> mag{};
  for (size_t k = 0; k <= halfN; ++k) {
    mag[k] = std::abs(fft[k]) * invScale;
  }

  const double minLog = std::log(20.0);
  const double maxLog = std::log(20000.0);
  const double nyq = sr * 0.5;
  for (int b = 0; b < bins; ++b) {
    const double frac0 = (b == 0) ? 0.0
                                  : (static_cast<double>(b) - 0.5) /
                                        static_cast<double>(bins - 1);
    const double frac1 = (b == bins - 1) ? 1.0
                                         : (static_cast<double>(b) + 0.5) /
                                               static_cast<double>(bins - 1);
    const double f0 =
        std::min(nyq, std::exp(minLog + frac0 * (maxLog - minLog)));
    const double f1 =
        std::min(nyq, std::exp(minLog + frac1 * (maxLog - minLog)));
    const double fc = std::min(nyq, std::exp(minLog + (static_cast<double>(b) /
                                                       std::max(1, bins - 1)) *
                                                          (maxLog - minLog)));

    const double k0f = (f0 * static_cast<double>(FFT_N)) / sr;
    const double k1f = (f1 * static_cast<double>(FFT_N)) / sr;
    const size_t kStart = static_cast<size_t>(std::floor(k0f));
    const size_t kEnd = static_cast<size_t>(std::ceil(k1f));

    double peakMag = 0.0;
    if (kEnd > kStart + 1) {
      for (size_t k = std::clamp<size_t>(kStart, 1, halfN);
           k <= std::clamp<size_t>(kEnd, 1, halfN); ++k) {
        peakMag = std::max(peakMag, mag[k]);
      }
    } else {
      const double kf = std::clamp((fc * static_cast<double>(FFT_N)) / sr, 1.0,
                                   static_cast<double>(halfN));
      const size_t lo = static_cast<size_t>(std::floor(kf));
      const size_t hi = std::min(halfN, lo + 1);
      const double t = kf - static_cast<double>(lo);
      peakMag = mag[lo] * (1.0 - t) + mag[hi] * t;
    }

    const double db = (peakMag > 1e-5) ? (20.0 * std::log10(peakMag)) : -90.0;
    result.append(std::clamp(db, -90.0, 6.0));
  }
  return result;
}

// =============================================================================
// Spec v3.8.3 §11.1 / Appendix A: Global & Per-DSP Presets (P3 & P5)
// =============================================================================

namespace {

struct ScopedPresetApplyGuard {
  bool &flag;
  bool prev;
  explicit ScopedPresetApplyGuard(bool &f) noexcept : flag(f), prev(f) {
    flag = true;
  }
  ~ScopedPresetApplyGuard() { flag = prev; }
};

QVariantMap presetSummaryToMap(const engine::preset::DspPresetSummary &s) {
  QVariantMap m;
  m.insert(QStringLiteral("id"), s.id);
  m.insert(QStringLiteral("name"), s.name);
  m.insert(QStringLiteral("kind"), engine::preset::dspKindToString(s.kind));
  m.insert(QStringLiteral("scope"), engine::preset::dspScopeToString(s.scope));
  m.insert(QStringLiteral("target"),
           s.kind == engine::preset::DspPresetKind::Global
               ? QStringLiteral("all")
               : engine::preset::dspTargetToString(s.target));
  m.insert(QStringLiteral("isFactory"), s.isFactory);
  m.insert(QStringLiteral("createdAt"), s.createdAt);
  m.insert(QStringLiteral("modifiedAt"), s.modifiedAt);
  return m;
}

} // namespace

bool EngineController::isGeqGlobalBypass() const noexcept {
  return m_geqGlobalBypass.load(std::memory_order_relaxed);
}

void EngineController::applyGeqEffectiveBypassToPipeline() {
  const bool effectiveBypass =
      m_geqBypassed.load(std::memory_order_relaxed) ||
      m_geqGlobalBypass.load(std::memory_order_relaxed);
  m_uiGeq.setEnabled(!effectiveBypass);
  if (m_pipeline) {
    engine::dsp::DspCommand cmd;
    cmd.type = engine::dsp::DspCommandType::SetNodeBypass;
    cmd.index = m_masterNodeIndices[1].load(std::memory_order_relaxed);
    cmd.subIndex = 0;
    cmd.boolFlag1 = effectiveBypass ? 1 : 0;
    (void)m_pipeline->paramQueue().push(cmd);
  }
  if (m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }
}

void EngineController::setGeqGlobalBypass(bool bypass) {
  const bool prev =
      m_geqGlobalBypass.exchange(bypass, std::memory_order_relaxed);
  if (prev == bypass) {
    return;
  }
  // Spec §11.1: GEQ全体バイパス is temporary bypass independent of DSP node
  // ON/OFF, excluded from presets, preset-applied indicators, and Global
  // `modified` diff.
  applyGeqEffectiveBypassToPipeline();
  emit geqParametersChanged();
  emit diagnosticsChanged();
  log::LogService::instance().log(
      "DSP", "GeqGlobalBypass", "Success",
      QString("GEQ Global Bypass %1").arg(bypass ? "Engaged" : "Disengaged"),
      "DSPNode", "GEQ");
}

bool EngineController::isPeqGlobalBypass() const noexcept {
  return m_peqGlobalBypass.load(std::memory_order_relaxed);
}

void EngineController::applyPeqEffectiveBypassToPipeline() {
  const bool effectiveBypass =
      m_peqBypassed.load(std::memory_order_relaxed) ||
      m_peqGlobalBypass.load(std::memory_order_relaxed);
  m_uiPeq.setEnabled(!effectiveBypass);
  if (m_pipeline) {
    engine::dsp::DspCommand cmd;
    cmd.type = engine::dsp::DspCommandType::SetNodeBypass;
    cmd.index = m_masterNodeIndices[0].load(std::memory_order_relaxed);
    cmd.subIndex = 0;
    cmd.boolFlag1 = effectiveBypass ? 1 : 0;
    (void)m_pipeline->paramQueue().push(cmd);
  }
  if (m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }
}

void EngineController::setPeqGlobalBypass(bool bypass) {
  const bool prev =
      m_peqGlobalBypass.exchange(bypass, std::memory_order_relaxed);
  if (prev == bypass) {
    return;
  }
  // Temporary PEQ bypass independent of DSP node ON/OFF,
  // excluded from presets, preset-applied indicators, and Global `modified`
  // diff.
  applyPeqEffectiveBypassToPipeline();
  emit peqParametersChanged();
  emit diagnosticsChanged();
  log::LogService::instance().log(
      "DSP", "PeqGlobalBypass", "Success",
      QString("PEQ Global Bypass %1").arg(bypass ? "Engaged" : "Disengaged"),
      "DSPNode", "PEQ");
}

void EngineController::setHpfNodeEnabled(bool enabled) {
  if (m_uiFilter.isHpfEnabled() == enabled &&
      (!enabled || !m_filterBypassed.load(std::memory_order_relaxed))) {
    return;
  }
  const bool lpfOn = m_uiFilter.isLpfEnabled();
  const bool outerFilterBypass = !(enabled || lpfOn);
  {
    ScopedPresetApplyGuard guard(m_applyingDspPreset);
    setDspNodeBypass(QStringLiteral("Filter"), outerFilterBypass);
    setFilterParams(m_uiFilter.hpfFrequency(), enabled,
                    static_cast<int>(m_uiFilter.hpfSlope()),
                    m_uiFilter.lpfFrequency(), lpfOn,
                    static_cast<int>(m_uiFilter.lpfSlope()), m_uiFilter.hpfQ(),
                    m_uiFilter.lpfQ());
  }
  notifyDspNodeBypassChanged();
  if (m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }
}

void EngineController::setLpfNodeEnabled(bool enabled) {
  if (m_uiFilter.isLpfEnabled() == enabled &&
      (!enabled || !m_filterBypassed.load(std::memory_order_relaxed))) {
    return;
  }
  const bool hpfOn = m_uiFilter.isHpfEnabled();
  const bool outerFilterBypass = !(hpfOn || enabled);
  {
    ScopedPresetApplyGuard guard(m_applyingDspPreset);
    setDspNodeBypass(QStringLiteral("Filter"), outerFilterBypass);
    setFilterParams(m_uiFilter.hpfFrequency(), hpfOn,
                    static_cast<int>(m_uiFilter.hpfSlope()),
                    m_uiFilter.lpfFrequency(), enabled,
                    static_cast<int>(m_uiFilter.lpfSlope()), m_uiFilter.hpfQ(),
                    m_uiFilter.lpfQ());
  }
  notifyDspNodeBypassChanged();
  if (m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }
}

engine::preset::GlobalDspPresetData
EngineController::captureCurrentGlobalDspState() const {
  using namespace engine::preset;
  GlobalDspPresetData g = GlobalDspPresetData::unity();

  // 1. PEQ (Mastering Chain)
  g.peq.preampDb = m_uiPeq.preampDb();
  for (size_t i = 0; i < ParametricEQ::BANDS_PER_CHANNEL; ++i) {
    const auto &lb = m_uiPeq.leftBand(i);
    g.peq.leftBands[i].freqHz = lb.frequency;
    g.peq.leftBands[i].gainDb = lb.gainDb;
    g.peq.leftBands[i].q = lb.Q;
    g.peq.leftBands[i].type = lb.type;
    g.peq.leftBands[i].enabled = lb.enabled;

    const auto &rb = m_uiPeq.rightBand(i);
    g.peq.rightBands[i].freqHz = rb.frequency;
    g.peq.rightBands[i].gainDb = rb.gainDb;
    g.peq.rightBands[i].q = rb.Q;
    g.peq.rightBands[i].type = rb.type;
    g.peq.rightBands[i].enabled = rb.enabled;
  }
  g.peq.overflowLeft.clear();
  for (const auto &ob : m_uiPeq.overflowLeftBands()) {
    PeqBandPreset b;
    b.freqHz = ob.frequency;
    b.gainDb = ob.gainDb;
    b.q = ob.Q;
    b.type = ob.type;
    b.enabled = ob.enabled;
    g.peq.overflowLeft.push_back(std::move(b));
  }
  g.peq.overflowRight.clear();
  for (const auto &ob : m_uiPeq.overflowRightBands()) {
    PeqBandPreset b;
    b.freqHz = ob.frequency;
    b.gainDb = ob.gainDb;
    b.q = ob.Q;
    b.type = ob.type;
    b.enabled = ob.enabled;
    g.peq.overflowRight.push_back(std::move(b));
  }

  // 2. GEQ
  for (size_t i = 0; i < GraphicEQ::NUM_BANDS; ++i) {
    g.geq.gainsDb[i] = m_uiGeq.bandGain(i);
    g.geq.bandEnabled[i] = m_uiGeq.isBandEnabled(i);
  }

  // 3. HPF & LPF
  g.hpf.cutoffHz = m_uiFilter.hpfFrequency();
  g.hpf.q = m_uiFilter.hpfQ();
  g.hpf.slopeDbOct = HighLowPassFilter::slopeToDbPerOct(m_uiFilter.hpfSlope());

  g.lpf.cutoffHz = m_uiFilter.lpfFrequency();
  g.lpf.q = m_uiFilter.lpfQ();
  g.lpf.slopeDbOct = HighLowPassFilter::slopeToDbPerOct(m_uiFilter.lpfSlope());

  // 4. Compressor
  g.compressor.thresholdDb = m_uiComp.thresholdDb();
  g.compressor.ratio = m_uiComp.ratio();
  g.compressor.attackMs = m_uiComp.attackMs();
  g.compressor.releaseMs = m_uiComp.releaseMs();
  g.compressor.kneeDb = m_uiComp.kneeDb();
  g.compressor.makeupDb = m_uiComp.makeupGainDb();

  // 5. Limiter (Lookahead excluded per A.8)
  g.limiter.ceilingDbfs = m_uiLimiter.ceilingDb();
  g.limiter.releaseMs = m_uiLimiter.releaseMs();

  // 6. Reverb (Tail mode excluded per A.9)
  g.reverb.decayS = m_uiReverb.decaySeconds();
  g.reverb.predelayMs = m_uiReverb.predelayMs();
  g.reverb.size = m_uiReverb.roomSize();
  g.reverb.damping = m_uiReverb.damping();
  g.reverb.wetDryPct = std::clamp(m_uiReverb.wetLevel() * 100.0, 0.0, 100.0);

  // 7. DSP Node ON/OFF (excluding GEQ global bypass, Trim, Master, External
  // Insert, LC)
  const bool outerFilterActive =
      !m_filterBypassed.load(std::memory_order_relaxed);
  g.setNodeEnabled(DspPresetTarget::Peq,
                   !m_peqBypassed.load(std::memory_order_relaxed));
  g.setNodeEnabled(DspPresetTarget::Geq,
                   !m_geqBypassed.load(std::memory_order_relaxed));
  g.setNodeEnabled(DspPresetTarget::Hpf,
                   outerFilterActive && m_uiFilter.isHpfEnabled());
  g.setNodeEnabled(DspPresetTarget::Lpf,
                   outerFilterActive && m_uiFilter.isLpfEnabled());
  g.setNodeEnabled(DspPresetTarget::Compressor,
                   !m_compBypassed.load(std::memory_order_relaxed));
  g.setNodeEnabled(DspPresetTarget::Limiter,
                   !m_limiterBypassed.load(std::memory_order_relaxed));
  g.setNodeEnabled(DspPresetTarget::Reverb,
                   !m_reverbBypassed.load(std::memory_order_relaxed));
  return g;
}

void EngineController::notifyManualDspParamChanged() {
  if (m_applyingDspPreset) {
    return;
  }
  const auto cur = captureCurrentGlobalDspState();
  {
    std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
    m_presetStateTracker.onManualParameterChanged(cur);
  }
  emit dspPresetStateChanged();
}

void EngineController::notifyDspNodeBypassChanged() {
  if (m_applyingDspPreset) {
    return;
  }
  const auto cur = captureCurrentGlobalDspState();
  {
    std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
    m_presetStateTracker.onDspNodeBypassToggled(cur);
  }
  emit dspPresetStateChanged();
}

void EngineController::applyPeqPresetData(
    const engine::preset::PeqPresetData &peq) {
  std::vector<ParametricEQ::BandConfig> leftVec;
  std::vector<ParametricEQ::BandConfig> rightVec;
  leftVec.reserve(ParametricEQ::BANDS_PER_CHANNEL + peq.overflowLeft.size());
  rightVec.reserve(ParametricEQ::BANDS_PER_CHANNEL + peq.overflowRight.size());

  auto toBandCfg = [](const engine::preset::PeqBandPreset &b) {
    ParametricEQ::BandConfig cfg;
    cfg.frequency = b.freqHz;
    cfg.gainDb = b.gainDb;
    cfg.Q = b.q;
    cfg.type = b.type;
    cfg.enabled = b.enabled;
    return cfg;
  };
  for (size_t i = 0; i < ParametricEQ::BANDS_PER_CHANNEL; ++i) {
    leftVec.push_back(toBandCfg(peq.leftBands[i]));
    rightVec.push_back(toBandCfg(peq.rightBands[i]));
  }
  for (const auto &ob : peq.overflowLeft)
    leftVec.push_back(toBandCfg(ob));
  for (const auto &ob : peq.overflowRight)
    rightVec.push_back(toBandCfg(ob));

  (void)m_uiPeq.importBandsWithReport(leftVec, rightVec);
  m_uiPeq.setPreampDb(peq.preampDb);

  if (m_pipeline) {
    std::array<engine::dsp::ContinuousDspParameters::PeqBandConfig, 24> lArr{};
    std::array<engine::dsp::ContinuousDspParameters::PeqBandConfig, 24> rArr{};
    for (size_t b = 0; b < ParametricEQ::BANDS_PER_CHANNEL; ++b) {
      const auto &lb = m_uiPeq.leftBand(b);
      lArr[b].frequency = static_cast<float>(lb.frequency);
      lArr[b].gainDb = static_cast<float>(lb.gainDb);
      lArr[b].Q = static_cast<float>(lb.Q);
      lArr[b].type = static_cast<uint8_t>(lb.type);
      lArr[b].enabled = lb.enabled ? 1 : 0;
      lArr[b].modified = 1;

      const auto &rb = m_uiPeq.rightBand(b);
      rArr[b].frequency = static_cast<float>(rb.frequency);
      rArr[b].gainDb = static_cast<float>(rb.gainDb);
      rArr[b].Q = static_cast<float>(rb.Q);
      rArr[b].type = static_cast<uint8_t>(rb.type);
      rArr[b].enabled = rb.enabled ? 1 : 0;
      rArr[b].modified = 1;
    }
    m_pipeline->paramMailbox().applyPeqPreset(lArr, rArr,
                                              static_cast<float>(peq.preampDb));
    m_pipeline->invalidateLevel1Measurement();
  }
  emit peqParametersChanged();
}

void EngineController::applyGeqPresetData(
    const engine::preset::GeqPresetData &geq) {
  std::array<float, 32> gainsF{};
  for (size_t b = 0; b < GraphicEQ::NUM_BANDS; ++b) {
    m_uiGeq.setBandEnabled(b, geq.bandEnabled[b]);
    m_uiGeq.setBandGain(b, geq.gainsDb[b]);
    gainsF[b] = static_cast<float>(geq.gainsDb[b]);
  }
  if (m_pipeline) {
    for (size_t b = 0; b < GraphicEQ::NUM_BANDS; ++b) {
      m_pipeline->paramMailbox().setGeqBandEnabled(b, geq.bandEnabled[b]);
    }
    m_pipeline->paramMailbox().setAllGeqBandGains(gainsF);
  }
  emit geqParametersChanged();
}

void EngineController::applyHpfPresetData(
    const engine::preset::HpfPresetData &hpf, const bool *optEnabled) {
  const bool hpfOn = optEnabled ? *optEnabled : m_uiFilter.isHpfEnabled();
  const int hpfSlopeCode =
      static_cast<int>(HighLowPassFilter::slopeFromDbPerOct(hpf.slopeDbOct));
  setFilterParams(hpf.cutoffHz, hpfOn, hpfSlopeCode, m_uiFilter.lpfFrequency(),
                  m_uiFilter.isLpfEnabled(),
                  static_cast<int>(m_uiFilter.lpfSlope()), hpf.q,
                  m_uiFilter.lpfQ());
}

void EngineController::applyLpfPresetData(
    const engine::preset::LpfPresetData &lpf, const bool *optEnabled) {
  const bool lpfOn = optEnabled ? *optEnabled : m_uiFilter.isLpfEnabled();
  const int lpfSlopeCode =
      static_cast<int>(HighLowPassFilter::slopeFromDbPerOct(lpf.slopeDbOct));
  setFilterParams(m_uiFilter.hpfFrequency(), m_uiFilter.isHpfEnabled(),
                  static_cast<int>(m_uiFilter.hpfSlope()), lpf.cutoffHz, lpfOn,
                  lpfSlopeCode, m_uiFilter.hpfQ(), lpf.q);
}

void EngineController::applyCompressorPresetData(
    const engine::preset::CompressorPresetData &comp) {
  setCompressorParams(comp.thresholdDb, comp.ratio, comp.attackMs,
                      comp.releaseMs, comp.makeupDb, comp.kneeDb);
}

void EngineController::applyLimiterPresetData(
    const engine::preset::LimiterPresetData &lim) {
  // Lookahead is excluded from presets per Appendix A.8; preserve
  // implementation fixed value.
  setLimiterParams(lim.ceilingDbfs, lim.releaseMs, m_uiLimiter.lookaheadMs());
}

void EngineController::applyReverbPresetData(
    const engine::preset::ReverbPresetData &rev) {
  // Tail mode is excluded from presets per Appendix A.9; preserve current
  // tailPreserving setting.
  setReverbParams(rev.size, rev.damping,
                  std::clamp(rev.wetDryPct / 100.0, 0.0, 1.0), rev.predelayMs,
                  m_uiReverb.isTailPreserving(), rev.decayS);
}

bool EngineController::applyValidatedDspPresetDocument(
    const engine::preset::DspPresetDocument &doc,
    const engine::preset::PresetValidationReport &report) {
  using namespace engine::preset;

  // Store latest validation report
  {
    std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
    m_lastDspPresetReport = report;
  }

  if (!report.ok) {
    QJsonObject det;
    det.insert(QStringLiteral("preset_id"), doc.id);
    det.insert(QStringLiteral("preset_name"), doc.name);
    det.insert(QStringLiteral("kind"), dspKindToString(doc.kind));
    det.insert(QStringLiteral("target"), doc.kind == DspPresetKind::Global
                                             ? QStringLiteral("all")
                                             : dspTargetToString(doc.target));
    det.insert(QStringLiteral("error"), report.errorMessage);
    const int32_t errCode =
        report.errorMessage.contains(QStringLiteral("not found"),
                                     Qt::CaseInsensitive)
            ? log::ErrorCode::PresetNotFound
            : log::ErrorCode::PresetParseFailed;
    log::LogService::instance().log(
        "PresetManagement", "ApplyDspPreset", "Failed",
        QString("Rejected DSP preset '%1': %2")
            .arg(doc.name, report.errorMessage),
        "Preset", doc.id.isEmpty() ? doc.name : doc.id,
        QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
        QString(), QString(), errCode, 0.0);
    return false;
  }

  // All-or-nothing atomic application guarded so internal setters do not fire
  // manual-edit transitions
  {
    ScopedPresetApplyGuard guard(m_applyingDspPreset);
    if (doc.kind == DspPresetKind::Global) {
      const auto &g = doc.global;
      applyPeqPresetData(g.peq);
      applyGeqPresetData(g.geq);

      const bool hpfOn = g.isNodeEnabled(DspPresetTarget::Hpf);
      const bool lpfOn = g.isNodeEnabled(DspPresetTarget::Lpf);
      const int hpfSlopeCode = static_cast<int>(
          HighLowPassFilter::slopeFromDbPerOct(g.hpf.slopeDbOct));
      const int lpfSlopeCode = static_cast<int>(
          HighLowPassFilter::slopeFromDbPerOct(g.lpf.slopeDbOct));
      setFilterParams(g.hpf.cutoffHz, hpfOn, hpfSlopeCode, g.lpf.cutoffHz,
                      lpfOn, lpfSlopeCode, g.hpf.q, g.lpf.q);

      applyCompressorPresetData(g.compressor);
      applyLimiterPresetData(g.limiter);
      applyReverbPresetData(g.reverb);

      // Apply all 7 DSP node ON/OFF flags (GEQ global bypass remains untouched
      // per §11.1)
      setDspNodeBypass(QStringLiteral("PEQ"),
                       !g.isNodeEnabled(DspPresetTarget::Peq));
      setDspNodeBypass(QStringLiteral("GEQ"),
                       !g.isNodeEnabled(DspPresetTarget::Geq));
      setDspNodeBypass(QStringLiteral("Filter"), !(hpfOn || lpfOn));
      setDspNodeBypass(QStringLiteral("Compressor"),
                       !g.isNodeEnabled(DspPresetTarget::Compressor));
      setDspNodeBypass(QStringLiteral("Limiter"),
                       !g.isNodeEnabled(DspPresetTarget::Limiter));
      setDspNodeBypass(QStringLiteral("Reverb"),
                       !g.isNodeEnabled(DspPresetTarget::Reverb));
    } else {
      switch (doc.target) {
      case DspPresetTarget::Peq:
        applyPeqPresetData(doc.global.peq);
        break;
      case DspPresetTarget::Geq:
        applyGeqPresetData(doc.global.geq);
        break;
      case DspPresetTarget::Hpf:
        applyHpfPresetData(doc.global.hpf, nullptr);
        break;
      case DspPresetTarget::Lpf:
        applyLpfPresetData(doc.global.lpf, nullptr);
        break;
      case DspPresetTarget::Compressor:
        applyCompressorPresetData(doc.global.compressor);
        break;
      case DspPresetTarget::Limiter:
        applyLimiterPresetData(doc.global.limiter);
        break;
      case DspPresetTarget::Reverb:
        applyReverbPresetData(doc.global.reverb);
        break;
      case DspPresetTarget::Count:
        return false;
      }
    }
  }

  // Synchronize Render template chain so Render outputs reflect Global/Per-DSP
  // presets (Spec §11.1)
  if (m_syncMasterDspToRender.load(std::memory_order_relaxed)) {
    syncMasterDspToRenderEngine();
  }

  // Update Application Controller state machine (P5)
  const auto curState = captureCurrentGlobalDspState();
  {
    std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
    if (doc.kind == DspPresetKind::Global) {
      m_presetStateTracker.onGlobalPresetApplied(doc.id, doc.name, doc.global,
                                                 curState);
    } else {
      m_presetStateTracker.onPerDspPresetApplied(doc.target, curState);
    }
  }

  // Log application with id, name, kind, target, and any validation warnings
  QJsonObject det;
  det.insert(QStringLiteral("preset_id"), doc.id);
  det.insert(QStringLiteral("preset_name"), doc.name);
  det.insert(QStringLiteral("kind"), dspKindToString(doc.kind));
  det.insert(QStringLiteral("scope"), dspScopeToString(doc.scope));
  det.insert(QStringLiteral("target"), doc.kind == DspPresetKind::Global
                                           ? QStringLiteral("all")
                                           : dspTargetToString(doc.target));
  det.insert(QStringLiteral("migrated_from_legacy"), report.migratedFromLegacy);
  {
    const bool syncOn = m_syncMasterDspToRender.load(std::memory_order_relaxed);
    const bool globalByp = m_globalDspBypass.load(std::memory_order_relaxed);
    const bool peqEffOn = !m_peqBypassed.load(std::memory_order_relaxed) &&
                          !m_peqGlobalBypass.load(std::memory_order_relaxed);
    det.insert(QStringLiteral("sync_master_dsp"), syncOn);
    det.insert(QStringLiteral("include_peq"),
               m_renderIncludePeq.load(std::memory_order_relaxed));
    det.insert(QStringLiteral("enable_master_dsp"), syncOn && !globalByp);
    det.insert(QStringLiteral("peq_bypassed"),
               m_peqBypassed.load(std::memory_order_relaxed));
    det.insert(QStringLiteral("peq_global_bypass"),
               m_peqGlobalBypass.load(std::memory_order_relaxed));
    det.insert(QStringLiteral("global_dsp_bypass"), globalByp);
    det.insert(QStringLiteral("ui_peq"),
               engine::render::RenderEngine::buildPeqDigest(m_uiPeq, peqEffOn));
    det.insert(QStringLiteral("template_peq"),
               engine::render::RenderEngine::buildPeqDigest(
                   m_renderEngine.captureTemplateSnapshot()));
  }
  if (report.hasWarnings()) {
    det.insert(QStringLiteral("warnings"),
               QJsonArray::fromStringList(report.warnings));
    det.insert(QStringLiteral("clamped"),
               QJsonArray::fromStringList(report.clampedFields));
    det.insert(QStringLiteral("unknown_keys"),
               QJsonArray::fromStringList(report.unknownKeys));
    det.insert(QStringLiteral("unknown_enums"),
               QJsonArray::fromStringList(report.unknownEnumFields));
    det.insert(QStringLiteral("peq_overflow_left"),
               static_cast<int>(report.peqOverflowLeft));
    det.insert(QStringLiteral("peq_overflow_right"),
               static_cast<int>(report.peqOverflowRight));
  }
  log::LogService::instance().log(
      "PresetManagement", "ApplyDspPreset",
      report.hasWarnings() ? "Warning" : "Success",
      QString("Applied %1 DSP preset '%2' (target=%3)")
          .arg(dspKindToString(doc.kind), doc.name,
               doc.kind == DspPresetKind::Global
                   ? QStringLiteral("all")
                   : dspTargetToString(doc.target)),
      "Preset", doc.id,
      QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)));

  emit dspPresetStateChanged();
  emit presetManagementChanged();
  emit diagnosticsChanged();
  return true;
}

QString EngineController::activeGlobalPresetId() const {
  std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
  return m_presetStateTracker.activeGlobalId();
}

QString EngineController::activeGlobalPresetName() const {
  std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
  return m_presetStateTracker.activeGlobalName();
}

bool EngineController::isGlobalPresetModified() const {
  std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
  return m_presetStateTracker.isGlobalModified();
}

QVariantMap EngineController::dspPresetIndicators() const {
  std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
  return m_presetStateTracker.dspPresetIndicatorsMap();
}

bool EngineController::isDspPresetApplied(const QString &target) const {
  engine::preset::DspPresetTarget t = engine::preset::DspPresetTarget::Peq;
  if (!engine::preset::dspTargetFromString(target, t)) {
    return false;
  }
  std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
  return m_presetStateTracker.isDspPresetApplied(t);
}

QVariantList EngineController::listGlobalDspPresets() const {
  QVariantList out;
  for (const auto &s :
       m_presetManager.listDspPresets(engine::preset::DspPresetKind::Global)) {
    out.append(presetSummaryToMap(s));
  }
  return out;
}

QVariantList EngineController::listPerDspPresets(const QString &target) const {
  QVariantList out;
  engine::preset::DspPresetTarget t = engine::preset::DspPresetTarget::Peq;
  if (!engine::preset::dspTargetFromString(target, t)) {
    return out;
  }
  for (const auto &s : m_presetManager.listDspPresets(
           engine::preset::DspPresetKind::PerDsp, t)) {
    out.append(presetSummaryToMap(s));
  }
  return out;
}

bool EngineController::hasUserDspPresetNamed(const QString &kind,
                                             const QString &target,
                                             const QString &name) const {
  const QString k = kind.trimmed().toLower();
  if (k == QLatin1String("listening")) {
    return m_presetManager.hasUserPreset(
        engine::preset::PresetCategories::ListeningCorrection, name);
  }
  const bool isGlobal = (k == QLatin1String("global"));
  engine::preset::DspPresetTarget t = engine::preset::DspPresetTarget::Peq;
  if (!isGlobal && !engine::preset::dspTargetFromString(target, t)) {
    return false;
  }
  return m_presetManager.hasUserDspPresetNamed(
      isGlobal ? engine::preset::DspPresetKind::Global
               : engine::preset::DspPresetKind::PerDsp,
      t, name);
}

bool EngineController::isBuiltInDspPreset(const QString &kind,
                                          const QString &target,
                                          const QString &idOrName) const {
  const QString k = kind.trimmed().toLower();
  if (k == QLatin1String("listening")) {
    return m_presetManager.isFactoryPreset(
        engine::preset::PresetCategories::ListeningCorrection, idOrName.trimmed());
  }
  const bool isGlobal = (k == QLatin1String("global"));
  engine::preset::DspPresetTarget t = engine::preset::DspPresetTarget::Peq;
  if (!isGlobal && !engine::preset::dspTargetFromString(target, t)) {
    return false;
  }
  return m_presetManager.isBuiltInDspPreset(
      isGlobal ? engine::preset::DspPresetKind::Global
               : engine::preset::DspPresetKind::PerDsp,
      t, idOrName);
}

bool EngineController::applyGlobalDspPreset(const QString &idOrName) {
  engine::preset::DspPresetDocument doc;
  engine::preset::PresetValidationReport report;
  if (!m_presetManager.loadDspPreset(engine::preset::DspPresetKind::Global,
                                     engine::preset::DspPresetTarget::Peq,
                                     idOrName, doc, report)) {
    doc.kind = engine::preset::DspPresetKind::Global;
    doc.name = idOrName;
    return applyValidatedDspPresetDocument(doc, report);
  }
  return applyValidatedDspPresetDocument(doc, report);
}

bool EngineController::applyPerDspPreset(const QString &target,
                                         const QString &idOrName) {
  engine::preset::DspPresetTarget t = engine::preset::DspPresetTarget::Peq;
  engine::preset::DspPresetDocument doc;
  engine::preset::PresetValidationReport report;
  if (!engine::preset::dspTargetFromString(target, t)) {
    report.ok = false;
    report.errorMessage = QStringLiteral("Unknown DSP target '%1'").arg(target);
    doc.kind = engine::preset::DspPresetKind::PerDsp;
    doc.name = idOrName;
    return applyValidatedDspPresetDocument(doc, report);
  }
  if (!m_presetManager.loadDspPreset(engine::preset::DspPresetKind::PerDsp, t,
                                     idOrName, doc, report)) {
    doc.kind = engine::preset::DspPresetKind::PerDsp;
    doc.target = t;
    doc.name = idOrName;
    return applyValidatedDspPresetDocument(doc, report);
  }
  return applyValidatedDspPresetDocument(doc, report);
}

bool EngineController::applyDspPresetFromFile(const QString &filePath) {
  engine::preset::DspPresetDocument doc;
  engine::preset::PresetValidationReport report;
  if (!m_presetManager.loadDspPresetFromFile(filePath, doc, report)) {
    doc.name = filePath;
    return applyValidatedDspPresetDocument(doc, report);
  }
  return applyValidatedDspPresetDocument(doc, report);
}

bool EngineController::saveGlobalDspPreset(const QString &name,
                                           bool overwrite) {
  engine::preset::DspPresetDocument doc;
  doc.kind = engine::preset::DspPresetKind::Global;
  doc.scope = engine::preset::DspPresetScope::Chain;
  doc.name = name.trimmed();
  doc.global = captureCurrentGlobalDspState();

  QString err;
  const bool ok = m_presetManager.saveUserDspPreset(doc, overwrite, &err);
  if (!ok) {
    engine::preset::PresetValidationReport rep;
    rep.ok = false;
    rep.errorMessage = err;
    {
      std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
      m_lastDspPresetReport = rep;
    }
    log::LogService::instance().log(
        "PresetManagement", "SaveDspPreset", "Failed",
        QString("Failed to save global DSP preset '%1': %2").arg(name, err),
        "Preset", name);
    return false;
  }

  const auto curState = captureCurrentGlobalDspState();
  {
    std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
    m_presetStateTracker.onGlobalPresetSaved(doc.id, doc.name, doc.global,
                                             curState);
    m_lastDspPresetReport = engine::preset::PresetValidationReport{};
  }
  log::LogService::instance().log(
      "PresetManagement", "SaveDspPreset", "Success",
      QString("Saved global DSP preset '%1' (id=%2)").arg(doc.name, doc.id),
      "Preset", doc.id);
  emit dspPresetStateChanged();
  emit presetManagementChanged();
  return true;
}

bool EngineController::savePerDspPreset(const QString &target,
                                        const QString &name, bool overwrite) {
  engine::preset::DspPresetTarget t = engine::preset::DspPresetTarget::Peq;
  if (!engine::preset::dspTargetFromString(target, t)) {
    return false;
  }

  engine::preset::DspPresetDocument doc;
  doc.kind = engine::preset::DspPresetKind::PerDsp;
  doc.target = t;
  doc.scope = (t == engine::preset::DspPresetTarget::Peq)
                  ? engine::preset::DspPresetScope::MasteringChain
                  : engine::preset::DspPresetScope::Chain;
  doc.name = name.trimmed();
  doc.global = captureCurrentGlobalDspState();

  QString err;
  const bool ok = m_presetManager.saveUserDspPreset(doc, overwrite, &err);
  if (!ok) {
    engine::preset::PresetValidationReport rep;
    rep.ok = false;
    rep.errorMessage = err;
    {
      std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
      m_lastDspPresetReport = rep;
    }
    log::LogService::instance().log(
        "PresetManagement", "SaveDspPreset", "Failed",
        QString("Failed to save per-DSP (%1) preset '%2': %3")
            .arg(target, name, err),
        "Preset", name);
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
    m_lastDspPresetReport = engine::preset::PresetValidationReport{};
  }
  log::LogService::instance().log(
      "PresetManagement", "SaveDspPreset", "Success",
      QString("Saved per-DSP (%1) preset '%2' (id=%3)")
          .arg(target, doc.name, doc.id),
      "Preset", doc.id);
  emit presetManagementChanged();
  return true;
}

bool EngineController::renameUserDspPreset(const QString &kind,
                                           const QString &target,
                                           const QString &id,
                                           const QString &newName,
                                           bool overwrite) {
  const QString k = kind.trimmed().toLower();
  if (k == QLatin1String("listening")) {
    QString err;
    const bool ok = m_presetManager.renamePreset(
        engine::preset::PresetCategories::ListeningCorrection, id, newName,
        overwrite, &err);
    if (!ok) {
      engine::preset::PresetValidationReport rep;
      rep.ok = false;
      rep.errorMessage = err;
      {
        std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
        m_lastDspPresetReport = rep;
      }
      log::LogService::instance().log(
          "PresetManagement", "RenameDspPreset", "Failed",
          QString("Failed to rename Listening Correction preset '%1' -> '%2': %3")
              .arg(id, newName, err),
          engine::preset::PresetCategories::ListeningCorrection, id);
      return false;
    }

    const QJsonObject renamedObj = m_presetManager.loadPreset(
        engine::preset::PresetCategories::ListeningCorrection, newName.trimmed());
    const QString finalName =
        renamedObj.value(QStringLiteral("name")).toString().trimmed().isEmpty()
            ? newName.trimmed()
            : renamedObj.value(QStringLiteral("name")).toString().trimmed();
    {
      std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
      m_lastDspPresetReport = engine::preset::PresetValidationReport{};
    }
    if (m_listeningPresetName == id) {
      m_listeningPresetName = finalName;
      if (SettingsManager::instance().isLoaded() &&
          !m_applyingInitialSettings) {
        SettingsManager::instance().setListeningPreset(finalName);
      }
      emit listeningPresetChanged(m_listeningPresetName);
    } else if (SettingsManager::instance().isLoaded() &&
               !m_applyingInitialSettings &&
               SettingsManager::instance().listeningPreset() == id) {
      SettingsManager::instance().setListeningPreset(finalName);
    }
    log::LogService::instance().log(
        "PresetManagement", "RenameDspPreset", "Success",
        QString("Renamed Listening Correction preset '%1' -> '%2'")
            .arg(id, finalName),
        engine::preset::PresetCategories::ListeningCorrection, finalName);
    emit presetManagementChanged();
    return true;
  }

  const bool isGlobal = (k == QLatin1String("global"));
  engine::preset::DspPresetTarget t = engine::preset::DspPresetTarget::Peq;
  if (!isGlobal && !engine::preset::dspTargetFromString(target, t)) {
    return false;
  }

  QString err;
  const bool ok = m_presetManager.renameUserDspPreset(
      isGlobal ? engine::preset::DspPresetKind::Global
               : engine::preset::DspPresetKind::PerDsp,
      t, id, newName, overwrite, &err);
  if (!ok) {
    engine::preset::PresetValidationReport rep;
    rep.ok = false;
    rep.errorMessage = err;
    {
      std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
      m_lastDspPresetReport = rep;
    }
    log::LogService::instance().log(
        "PresetManagement", "RenameDspPreset", "Failed",
        QString("Failed to rename DSP preset '%1' -> '%2': %3")
            .arg(id, newName, err),
        "Preset", id);
    return false;
  }

  if (isGlobal) {
    std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
    m_presetStateTracker.onGlobalPresetRenamed(id, newName);
  }
  log::LogService::instance().log(
      "PresetManagement", "RenameDspPreset", "Success",
      QString("Renamed DSP preset '%1' -> '%2'").arg(id, newName), "Preset",
      id);
  emit dspPresetStateChanged();
  emit presetManagementChanged();
  return true;
}

bool EngineController::deleteUserDspPreset(const QString &kind,
                                           const QString &target,
                                           const QString &idOrName) {
  const QString k = kind.trimmed().toLower();
  if (k == QLatin1String("listening")) {
    QString err;
    if (m_presetManager.isFactoryPreset(
            engine::preset::PresetCategories::ListeningCorrection, idOrName)) {
      err = QStringLiteral("Cannot delete read-only built-in preset '%1'.")
                .arg(idOrName);
    } else if (!m_presetManager.deletePreset(
                   engine::preset::PresetCategories::ListeningCorrection,
                   idOrName)) {
      err = QStringLiteral("Listening Correction preset '%1' not found.")
                .arg(idOrName);
    }
    if (!err.isEmpty()) {
      engine::preset::PresetValidationReport rep;
      rep.ok = false;
      rep.errorMessage = err;
      {
        std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
        m_lastDspPresetReport = rep;
      }
      log::LogService::instance().log(
          "PresetManagement", "DeleteDspPreset", "Failed",
          QString("Failed to delete Listening Correction preset '%1': %2")
              .arg(idOrName, err),
          engine::preset::PresetCategories::ListeningCorrection, idOrName);
      return false;
    }

    {
      std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
      m_lastDspPresetReport = engine::preset::PresetValidationReport{};
    }
    if (m_listeningPresetName == idOrName) {
      m_listeningPresetName = QStringLiteral("Custom");
      if (SettingsManager::instance().isLoaded() &&
          !m_applyingInitialSettings) {
        SettingsManager::instance().setListeningPreset(
            QStringLiteral("Monitor Flat"));
      }
      emit listeningPresetChanged(m_listeningPresetName);
    } else if (SettingsManager::instance().isLoaded() &&
               !m_applyingInitialSettings &&
               SettingsManager::instance().listeningPreset() == idOrName) {
      SettingsManager::instance().setListeningPreset(
          QStringLiteral("Monitor Flat"));
    }
    log::LogService::instance().log(
        "PresetManagement", "DeleteDspPreset", "Success",
        QString("Deleted user Listening Correction preset '%1'").arg(idOrName),
        engine::preset::PresetCategories::ListeningCorrection, idOrName);
    emit presetManagementChanged();
    return true;
  }

  const bool isGlobal = (k == QLatin1String("global"));
  engine::preset::DspPresetTarget t = engine::preset::DspPresetTarget::Peq;
  if (!isGlobal && !engine::preset::dspTargetFromString(target, t)) {
    return false;
  }

  QString err;
  const bool ok = m_presetManager.deleteUserDspPreset(
      isGlobal ? engine::preset::DspPresetKind::Global
               : engine::preset::DspPresetKind::PerDsp,
      t, idOrName, &err);
  if (!ok) {
    engine::preset::PresetValidationReport rep;
    rep.ok = false;
    rep.errorMessage = err;
    {
      std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
      m_lastDspPresetReport = rep;
    }
    log::LogService::instance().log(
        "PresetManagement", "DeleteDspPreset", "Failed",
        QString("Failed to delete DSP preset '%1': %2").arg(idOrName, err),
        "Preset", idOrName);
    return false;
  }

  log::LogService::instance().log(
      "PresetManagement", "DeleteDspPreset", "Success",
      QString("Deleted user DSP preset '%1'").arg(idOrName), "Preset",
      idOrName);
  emit presetManagementChanged();
  return true;
}

QVariantMap EngineController::lastDspPresetReport() const {
  std::lock_guard<std::mutex> lock(m_dspPresetStateMutex);
  return m_lastDspPresetReport.toVariantMap();
}

bool EngineController::isAnyDeckPlaying() const noexcept {
  if (!m_deckManager) {
    return false;
  }
  for (char cid : {'A', 'B', 'C', 'D'}) {
    if (const auto *d = m_deckManager->deck(cid)) {
      if (d->isPlaying()) {
        return true;
      }
    }
  }
  return false;
}

bool EngineController::isAudioOutputRunningLive() const noexcept {
  return m_audioOutput && !m_audioOutput->isOfflineSimulationMode() &&
         m_audioOutput->isRunning();
}

void EngineController::stopTimersForShutdown() {
  if (m_trackTimer) {
    m_trackTimer->stop();
  }
  if (m_dspTimer) {
    m_dspTimer->stop();
  }
  if (m_calProbeTimer) {
    m_calProbeTimer->stop();
  }
  if (m_settingsSaveDebounceTimer) {
    m_settingsSaveDebounceTimer->stop();
  }
}

void EngineController::beginAudioFadeOutForShutdown() {
  if (m_pipeline) {
    m_pipeline->setShutdownMute(true);
  }
  if (m_calActive) {
    finishHardwareCalibration(false, true);
  }
  if (m_insertNode) {
    const auto st = m_insertNode->bridge().state();
    if (st != engine::insert::InsertState::NotConfigured &&
        st != engine::insert::InsertState::Disconnected) {
      // Transition bridge safely to Disconnected without terminating external
      // host process
      m_insertNode->bridge().handleDisconnect();
      syncExternalInsertBypassToPipeline(true);
      emit externalInsertStatusChanged();
    }
  }
}

void EngineController::stopAllDecksForShutdown(const QString &reason) {
  if (!m_deckManager) {
    return;
  }
  const std::string r = reason.toStdString();
  for (char cid : {'A', 'B', 'C', 'D'}) {
    if (auto *d = m_deckManager->deck(cid)) {
      d->stop(r);
      emit deckStateChanged(QString(cid));
    }
  }
}

bool EngineController::shutdownAudioOutputWithTimeout(uint32_t timeoutMs,
                                                      QString *outBackendName) {
  if (outBackendName) {
    *outBackendName = m_activeAudioBackend;
  }
  m_audioControlManager.reset();
  if (!m_audioOutput) {
    return true;
  }
  const uint32_t testDelayMs =
      m_testAudioShutdownDelayMs.load(std::memory_order_acquire);
  std::shared_ptr<engine::backend::AudioOutput> sharedOut =
      std::move(m_audioOutput);
  auto donePromise = std::make_shared<std::promise<void>>();
  auto doneFuture = donePromise->get_future();
  std::thread stopThread([sharedOut, testDelayMs, donePromise]() mutable {
    if (testDelayMs > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(testDelayMs));
    }
    sharedOut->shutdown();
    sharedOut.reset();
    donePromise->set_value();
  });

  if (doneFuture.wait_for(std::chrono::milliseconds(timeoutMs)) ==
      std::future_status::ready) {
    if (stopThread.joinable()) {
      stopThread.join();
    }
    return true;
  }

  // Timeout exceeded: detach hung shutdown thread; sharedOut keeps AudioOutput
  // alive until the detached thread completes without UAF or leaks.
  if (stopThread.joinable()) {
    stopThread.detach();
  }
  return false;
}

void EngineController::stopBackgroundWorkersWithTimeout(
    uint32_t timeoutMs, QStringList *outTimedOutWorkers) {
  // 1. Level-match worker thread
  m_levelMatchCancel.store(true, std::memory_order_release);
  if (m_levelMatchThread.joinable()) {
    auto donePromise = std::make_shared<std::promise<void>>();
    auto doneFuture = donePromise->get_future();
    std::thread joinThread(
        [t = std::move(m_levelMatchThread), donePromise]() mutable {
          if (t.joinable()) {
            t.join();
          }
          donePromise->set_value();
        });
    if (doneFuture.wait_for(std::chrono::milliseconds(timeoutMs)) ==
        std::future_status::ready) {
      if (joinThread.joinable()) {
        joinThread.join();
      }
    } else {
      if (joinThread.joinable()) {
        joinThread.detach();
      }
      if (outTimedOutWorkers) {
        outTimedOutWorkers->append(QStringLiteral("LevelMatchWorker"));
      }
    }
  }

  // 2. Decoder worker threads (Decks A-D)
  if (m_deckManager) {
    std::vector<char> timedOutDecks;
    if (!m_deckManager->stopAllWorkersWithTimeout(timeoutMs, &timedOutDecks)) {
      m_hasDetachedDecoder.store(true, std::memory_order_release);
      if (outTimedOutWorkers) {
        for (char c : timedOutDecks) {
          outTimedOutWorkers->append(QStringLiteral("DecoderWorker_%1").arg(c));
        }
      }
    }
  }

  // 3. Waveform extractor background thread
  if (m_waveformExtractor) {
    if (!m_waveformExtractor->waitForStop(timeoutMs)) {
      m_hasDetachedWaveform.store(true, std::memory_order_release);
      if (outTimedOutWorkers) {
        outTimedOutWorkers->append(QStringLiteral("WaveformExtractor"));
      }
    }
  }
}

void EngineController::destroyManagedResourcesForShutdown() {
  stopTimersForShutdown();
  // Destroy in strict reverse ownership order (skip immediate delete if a
  // worker timed out and had to detach so it cannot suffer UAF while
  // finishing).
  m_audioControlManager.reset();
  m_audioOutput.reset();
  m_insertTransport.reset();
  m_insertNode.reset();
  m_pipeline.reset();
  if (!m_hasDetachedDecoder.load(std::memory_order_acquire)) {
    m_deckManager.reset();
  }
  if (!m_hasDetachedWaveform.load(std::memory_order_acquire)) {
    m_waveformExtractor.reset();
  }
}

} // namespace desk32::core
