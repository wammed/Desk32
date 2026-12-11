#include <QColor>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QProcess>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QUrl>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <unistd.h>

#include "core/ConsoleTheme.hpp"
#include "core/EngineController.hpp"
#include "core/LanguageManager.hpp"
#include "core/SettingsManager.hpp"
#include "core/ShutdownController.hpp"
#include "core/log/LogErrorCodes.hpp"
#include "core/log/LogService.hpp"
#include "core/log/QtLogBridge.hpp"
#include "engine/backend/AudioControlTypes.hpp"
#include "engine/backend/PipeWireAudioOutput.hpp"
#include "engine/preset/PresetManager.hpp"
#include "engine/render/RenderEngine.hpp"
#include "engine/render/RenderSequenceManager.hpp"
#include "engine/workspace/WorkspaceManager.hpp"

using desk32::core::EngineController;
using desk32::core::log::LogService;
using desk32::engine::backend::AudioOutputDeviceInfo;
using desk32::engine::backend::OutputPcmFormat;
using desk32::engine::preset::PresetManager;
using desk32::engine::render::RenderEngine;
using desk32::engine::render::RenderSequenceManager;
using desk32::engine::workspace::WorkspaceManager;

class TestOutputDeviceUi : public QObject {
  Q_OBJECT

private slots:
  void initTestCase();
  void cleanupTestCase();
  void testOutputDeviceEnumerationAndSelectionPanel();
  void testWorkspaceImportFailureUiDisplay();
  void testSettingsManagerPersistenceAndIntegration();
  void testDeckStateContractFolderSessionAndSeek();
  void testWorkspaceViewDeckSelectionLockAndFolderDiscard();
  void testWavPackFolderSessionAndWorkspaceFolderImport();
  void testFormatSupportAlignmentAndAacRejectionAllPaths();
  void testWmaAndDsdCodecRejectionAllPaths();
  void testEnumerationExclusionAndEmptyFolderVisibility();
  void testStartFromDeckAndAlbumRenderEnumerationExclusion();
  void testMainQmlCompilesWithOutputDevicePanel();
  void testBacklightGlowLayerCompliance();
  void testListeningPresetModalAndComboSync();
  void testDeckLockVisibilityAndOperationRejection();
  void testFolderSessionEndUiAndDeckBorderColors();
  void testLogViewFilteredExportIgnoresDisplayLimit();
  void testLogViewCurrentSessionFilter();
  void testDarkPaletteAppliedToQuickDialogs();
  void testQtQmlConsoleSuppressionAndLogRouting();

private:
  std::unique_ptr<QTemporaryDir> m_tempDir;
  std::unique_ptr<QQmlEngine> m_qmlEngine;
};

void TestOutputDeviceUi::initTestCase() {
  QQuickStyle::setStyle(QStringLiteral("Basic"));

  m_tempDir = std::make_unique<QTemporaryDir>();
  QVERIFY(m_tempDir->isValid());
  LogService::instance().start(m_tempDir->path() +
                               "/test_output_device_ui_log.db");
  PresetManager::instance().setCustomRootPath(m_tempDir->path() + "/presets");
  WorkspaceManager::instance().setConfigFilePathForTesting(m_tempDir->path() +
                                                           "/workspaces.json");
  WorkspaceManager::instance().resetForTesting();

  auto &ctrl = EngineController::instance();
  QVERIFY(ctrl.initialize(true));

  AudioOutputDeviceInfo dac1;
  dac1.nodeId = 101;
  dac1.name = "alsa_output.usb-dac";
  dac1.description = "Reference USB DAC";
  dac1.mediaClass = "Audio/Sink";
  dac1.isDefault = true;
  dac1.sampleRate = 96000;
  dac1.channels = 2;
  dac1.nativeFormat = OutputPcmFormat::S24_32LE;

  AudioOutputDeviceInfo dac2;
  dac2.nodeId = 102;
  dac2.name = "alsa_output.pci-builtin";
  dac2.description = "Built-in Analog Stereo";
  dac2.mediaClass = "Audio/Sink";
  dac2.isDefault = false;
  dac2.sampleRate = 48000;
  dac2.channels = 2;
  dac2.nativeFormat = OutputPcmFormat::F32LE;

  ctrl.audioOutput()->setSimulatedOutputDevices({dac1, dac2});

  qmlRegisterSingletonInstance("Desk32.Core", 1, 0, "SettingsManager",
                               &desk32::core::SettingsManager::instance());
  qmlRegisterSingletonInstance("Desk32.Core", 1, 0, "LanguageManager",
                               &LanguageManager::instance());
  qmlRegisterSingletonInstance("Desk32.Core", 1, 0, "EngineController",
                               &EngineController::instance());
  qmlRegisterSingletonInstance("Desk32.Core", 1, 0, "LogService",
                               &LogService::instance());
  qmlRegisterSingletonInstance("Desk32.Core", 1, 0, "WorkspaceManager",
                               &WorkspaceManager::instance());
  qmlRegisterSingletonInstance("Desk32.Core", 1, 0, "ShutdownController",
                               &desk32::core::ShutdownController::instance());

  // Share one QQmlEngine across test slots (mirrors main.cpp and avoids
  // repeated QQmlThread creation/teardown across slots within a single test
  // process).
  m_qmlEngine = std::make_unique<QQmlEngine>();
}

void TestOutputDeviceUi::cleanupTestCase() {
  m_qmlEngine.reset();
  if (auto *out = EngineController::instance().audioOutput()) {
    out->shutdown();
  }
  RenderEngine::instance().stop();
  WorkspaceManager::instance().resetForTesting();
  RenderSequenceManager::instance().close();
  LogService::instance().stop();
  desk32::core::SettingsManager::instance().resetForTesting();
  m_tempDir.reset();
}

void TestOutputDeviceUi::testOutputDeviceEnumerationAndSelectionPanel() {
  QVERIFY(m_qmlEngine != nullptr);
  const QUrl panelUrl = QUrl::fromLocalFile(
      QStringLiteral(DESK32_SOURCE_DIR "/qml/OutputDevicePanel.qml"));
  QQmlComponent component(m_qmlEngine.get(), panelUrl);
  if (component.isError()) {
    qWarning() << component.errors();
  }
  QVERIFY2(component.status() == QQmlComponent::Ready,
           qPrintable(component.errorString()));

  std::unique_ptr<QObject> panel(component.create());
  QVERIFY2(panel != nullptr, qPrintable(component.errorString()));

  // Verify initial enumeration populates both simulated sinks
  const QVariantList initialDevices = panel->property("devicesList").toList();
  QCOMPARE(initialDevices.size(), 2);
  QCOMPARE(initialDevices[0].toMap().value("name").toString(),
           QStringLiteral("alsa_output.usb-dac"));
  QCOMPARE(initialDevices[1].toMap().value("name").toString(),
           QStringLiteral("alsa_output.pci-builtin"));
  QCOMPARE(panel->property("isDefaultTargetSelected").toBool(), true);

  // Select a specific sink via panel QML method
  QVERIFY(QMetaObject::invokeMethod(
      panel.get(), "selectDevice",
      Q_ARG(QVariant, QStringLiteral("alsa_output.usb-dac")),
      Q_ARG(QVariant, QStringLiteral("Reference USB DAC"))));

  QCOMPARE(EngineController::instance().currentOutputDevice(),
           QStringLiteral("alsa_output.usb-dac"));
  QCOMPARE(panel->property("isDefaultTargetSelected").toBool(), false);
  QCOMPARE(panel->property("activeTargetId").toString(),
           QStringLiteral("alsa_output.usb-dac"));
  QCOMPARE(panel->property("statusIsError").toBool(), false);

  QVariant displayName;
  QVERIFY(QMetaObject::invokeMethod(panel.get(), "activeDeviceDisplayName",
                                    Q_RETURN_ARG(QVariant, displayName)));
  QCOMPARE(displayName.toString(), QStringLiteral("Reference USB DAC"));

  // Select second sink
  QVERIFY(QMetaObject::invokeMethod(
      panel.get(), "selectDevice",
      Q_ARG(QVariant, QStringLiteral("alsa_output.pci-builtin")),
      Q_ARG(QVariant, QStringLiteral("Built-in Analog Stereo"))));
  QCOMPARE(EngineController::instance().currentOutputDevice(),
           QStringLiteral("alsa_output.pci-builtin"));
  QCOMPARE(panel->property("statusIsError").toBool(), false);

  // Attempt nonexistent device selection -> error banner state
  QVERIFY(QMetaObject::invokeMethod(
      panel.get(), "selectDevice",
      Q_ARG(QVariant, QStringLiteral("nonexistent.sink")),
      Q_ARG(QVariant, QStringLiteral("Missing Device"))));
  QCOMPARE(panel->property("statusIsError").toBool(), true);
  QCOMPARE(EngineController::instance().currentOutputDevice(),
           QStringLiteral("alsa_output.pci-builtin"));

  // Revert back to System Default
  QVERIFY(QMetaObject::invokeMethod(
      panel.get(), "selectDevice", Q_ARG(QVariant, QStringLiteral("default")),
      Q_ARG(QVariant, QStringLiteral("System Default (PipeWire Auto)"))));
  QCOMPARE(panel->property("isDefaultTargetSelected").toBool(), true);
  QCOMPARE(panel->property("statusIsError").toBool(), false);
  QCOMPARE(EngineController::instance()
               .getAudioCapabilities()
               .value("targetDeviceId")
               .toString(),
           QString());
}

void TestOutputDeviceUi::testWorkspaceImportFailureUiDisplay() {
  auto &ws = WorkspaceManager::instance();
  const QString wsDir = m_tempDir->path() + "/ui_import_ws";
  const QString srcDir = m_tempDir->path() + "/ui_import_src";
  QVERIFY(QDir().mkpath(wsDir));
  QVERIFY(QDir().mkpath(srcDir));

  QString wsErr;
  QVERIFY2(ws.registerAndOpenWorkspace(wsDir, wsErr), qPrintable(wsErr));

  // Create a valid stereo WAV and a mono WAV for import testing
  const QString stereoWav = srcDir + "/stereo_ok.wav";
  const QString monoWav = srcDir + "/mono_bad.wav";
  const QString symWav = srcDir + "/sym_link.wav";
  const QString hardWav = srcDir + "/hard_link.wav";

  QProcess ffStereo;
  ffStereo.start("ffmpeg",
                 {"-y", "-f", "lavfi", "-i", "sine=frequency=440:duration=0.2",
                  "-ar", "48000", "-ac", "2", stereoWav});
  QVERIFY(ffStereo.waitForFinished(10000) && ffStereo.exitCode() == 0);

  QProcess ffMono;
  ffMono.start("ffmpeg",
               {"-y", "-f", "lavfi", "-i", "sine=frequency=440:duration=0.2",
                "-ar", "48000", "-ac", "1", monoWav});
  QVERIFY(ffMono.waitForFinished(10000) && ffMono.exitCode() == 0);

  QVERIFY(::symlink(stereoWav.toUtf8().constData(),
                    symWav.toUtf8().constData()) == 0);
  QVERIFY(::link(stereoWav.toUtf8().constData(),
                 hardWav.toUtf8().constData()) == 0);

  QVERIFY(m_qmlEngine != nullptr);
  const QUrl wsPanelUrl = QUrl::fromLocalFile(
      QStringLiteral(DESK32_SOURCE_DIR "/qml/WorkspacePanel.qml"));
  QQmlComponent component(m_qmlEngine.get(), wsPanelUrl);
  if (component.isError()) {
    qWarning() << component.errors();
  }
  QVERIFY2(component.status() == QQmlComponent::Ready,
           qPrintable(component.errorString()));

  std::unique_ptr<QObject> panel(component.create());
  QVERIFY2(panel != nullptr, qPrintable(component.errorString()));

  // 1. Symbolic link rejection -> error severity + feedback item populated
  const QVariantMap symRes = ws.importFileFromUi(symWav, QString());
  QVERIFY(QMetaObject::invokeMethod(panel.get(), "handleImportFileResult",
                                    Q_ARG(QVariant, symRes),
                                    Q_ARG(QVariant, false)));
  QCOMPARE(panel->property("statusSeverity").toString(),
           QStringLiteral("error"));
  QVERIFY(
      panel->property("statusNotice").toString().contains("Symbolic links"));
  QCOMPARE(panel->property("importFeedbackItems").toList().size(), 1);

  // 2. Hardlink rejection -> error severity + feedback item populated
  const QVariantMap hardRes = ws.importFileFromUi(hardWav, QString());
  QVERIFY(QMetaObject::invokeMethod(panel.get(), "handleImportFileResult",
                                    Q_ARG(QVariant, hardRes),
                                    Q_ARG(QVariant, false)));
  QCOMPARE(panel->property("statusSeverity").toString(),
           QStringLiteral("error"));
  QVERIFY(panel->property("statusNotice").toString().contains("Hard-linked"));
  QCOMPARE(panel->property("importFeedbackItems").toList().size(), 1);

  // 3. Non-stereo rejection -> error severity
  const QVariantMap monoRes = ws.importFileFromUi(monoWav, QString());
  QVERIFY(QMetaObject::invokeMethod(panel.get(), "handleImportFileResult",
                                    Q_ARG(QVariant, monoRes),
                                    Q_ARG(QVariant, false)));
  QCOMPARE(panel->property("statusSeverity").toString(),
           QStringLiteral("error"));
  QVERIFY(panel->property("statusNotice").toString().contains("Non-stereo") ||
          panel->property("statusNotice").toString().contains("Stereo"));
  QCOMPARE(panel->property("importFeedbackItems").toList().size(), 1);

  // Remove hardlink before importing stereo_ok.wav (so link count returns to 1)
  QVERIFY(QFile::remove(hardWav));
  const QVariantMap okRes = ws.importFileFromUi(stereoWav, QString());
  QVERIFY(QMetaObject::invokeMethod(panel.get(), "handleImportFileResult",
                                    Q_ARG(QVariant, okRes),
                                    Q_ARG(QVariant, false)));
  QCOMPARE(panel->property("statusSeverity").toString(),
           QStringLiteral("success"));
  QCOMPARE(panel->property("importFeedbackItems").toList().size(), 0);

  // 4. Folder import with mixed valid + mono failure -> error severity &
  // failure detail list
  const QVariantList folderRes = ws.importFolderFromUi(srcDir, QString());
  QVERIFY(QMetaObject::invokeMethod(panel.get(), "handleImportFolderResults",
                                    Q_ARG(QVariant, folderRes),
                                    Q_ARG(QVariant, false)));
  QCOMPARE(panel->property("statusSeverity").toString(),
           QStringLiteral("error"));
  QVERIFY(!panel->property("importFeedbackItems").toList().isEmpty());

  // 5. Deck ->WS copy failure emits deckWorkspaceImportFinished with ok=false
  // and reason
  auto &ctrl = EngineController::instance();
  QVERIFY(ctrl.loadTrack("A", wsDir + "/stereo_ok.wav"));
  QSignalSpy copySpy(&ctrl, &EngineController::deckWorkspaceImportFinished);
  QVERIFY(!ctrl.copyDeckTrackToWorkspace("A"));
  QCOMPARE(copySpy.count(), 1);
  const QList<QVariant> args = copySpy.takeFirst();
  QCOMPARE(args[0].toString(), QStringLiteral("A"));
  QCOMPARE(args[1].toBool(), false);
  QCOMPARE(args[2].toString(), QStringLiteral("SelfCopy"));
  QVERIFY(!args[3].toString().isEmpty());

  ws.resetForTesting();
}

void TestOutputDeviceUi::testSettingsManagerPersistenceAndIntegration() {
  auto &sm = desk32::core::SettingsManager::instance();
  const QString cfgPath = m_tempDir->path() + "/desk32_cfg/settings.json";
  sm.setConfigFilePathForTesting(cfgPath);
  QVERIFY(sm.load());
  QVERIFY(QFile::exists(cfgPath));
  QCOMPARE(sm.audioBackend(), QStringLiteral("PipeWire"));
  QCOMPARE(sm.audioBufferFrames(), 256);
  QCOMPARE(sm.audioPcmFormat(), QStringLiteral("F32LE"));
  QCOMPARE(sm.fullscreenOnStartup(), true);

  // Extensible dotted-key support for upcoming JACK / ALSA / DSP settings
  sm.setValue(QStringLiteral("audio.jack.auto_connect"), false);
  sm.setValue(QStringLiteral("audio.alsa.device"), QStringLiteral("hw:1,0"));
  sm.setValue(QStringLiteral("audio.alsa.exclusive_hw_direct"), true);
  sm.setLanguagePreference(QStringLiteral("ja"));
  sm.setFullscreenOnStartup(false);

  // Modify via EngineController -> persisted to settings.json automatically
  auto &ctrl = EngineController::instance();
  QVERIFY(ctrl.selectOutputDevice(QStringLiteral("alsa_output.usb-dac")));
  QVERIFY(ctrl.setOutputBufferFrames(512));
  ctrl.setOutputPcmFormat(QStringLiteral("S24_32LE"));
  ctrl.setLiveDitherEnabled(false);
  QVERIFY(ctrl.setFixedGraphSampleRate(96000.0));
  ctrl.setListeningPreset(QStringLiteral("Acoustic Clarity"));
  ctrl.setExternalInsertPosition(2);
  ctrl.setExternalInsertDisconnectPolicy(1);
  ctrl.setMasterGainL(0.65);
  ctrl.setMasterGainR(0.85);
  ctrl.setMasterBalance(-0.35);
  sm.setMasterLinkLR(false, false);
  ctrl.setDeckLevelMatchDb(QStringLiteral("A"), -3.5);
  ctrl.setDeckLevelMatchDb(QStringLiteral("B"), 4.2);
  ctrl.setDeckLevelMatchDb(QStringLiteral("C"), -1.0);
  ctrl.setDeckLevelMatchDb(QStringLiteral("D"), 2.5);
  QVERIFY(sm.save()); // Flush debounced console control writes like aboutToQuit

  // Reload from disk into fresh SettingsManager state and simulate restart
  // restore
  sm.setConfigFilePathForTesting(cfgPath);
  QVERIFY(sm.load());
  QCOMPARE(sm.languagePreference(), QStringLiteral("ja"));
  QCOMPARE(sm.fullscreenOnStartup(), false);
  QCOMPARE(sm.audioTargetDevice(), QStringLiteral("alsa_output.usb-dac"));
  QCOMPARE(sm.audioBufferFrames(), 512);
  QCOMPARE(sm.audioPcmFormat(), QStringLiteral("S24_32LE"));
  QCOMPARE(sm.liveDitherEnabled(), false);
  QCOMPARE(sm.audioFixedSampleRate(), 96000.0);
  QCOMPARE(sm.listeningPreset(), QStringLiteral("Acoustic Clarity"));
  QCOMPARE(sm.externalInsertPosition(), 2);
  QCOMPARE(sm.externalInsertDisconnectPolicy(), 1);
  QCOMPARE(sm.value(QStringLiteral("audio.jack.auto_connect")).toBool(), false);
  QCOMPARE(sm.value(QStringLiteral("audio.alsa.device")).toString(),
           QStringLiteral("hw:1,0"));
  QCOMPARE(sm.value(QStringLiteral("audio.alsa.exclusive_hw_direct")).toBool(),
           true);
  QVERIFY(std::abs(sm.masterGainL() - 0.65) < 1e-6);
  QVERIFY(std::abs(sm.masterGainR() - 0.85) < 1e-6);
  QVERIFY(std::abs(sm.masterBalance() - (-0.35)) < 1e-6);
  QCOMPARE(sm.masterLinkLR(), false);
  QVERIFY(std::abs(sm.deckTrimDb('A') - (-3.5)) < 1e-6);
  QVERIFY(std::abs(sm.deckTrimDb('B') - 4.2) < 1e-6);
  QVERIFY(std::abs(sm.deckTrimDb('C') - (-1.0)) < 1e-6);
  QVERIFY(std::abs(sm.deckTrimDb('D') - 2.5) < 1e-6);

  // Scramble runtime controller values, then verify
  // applyInitialSettingsIfLoaded restores them
  ctrl.setMasterGain(1.0);
  ctrl.setMasterBalance(0.0);
  ctrl.setDeckLevelMatchDb(QStringLiteral("A"), 0.0);
  ctrl.setDeckLevelMatchDb(QStringLiteral("B"), 0.0);
  // Re-load saved file so scrambled setMasterGain doesn't overwrite in-memory
  // sm
  sm.setConfigFilePathForTesting(cfgPath);
  QVERIFY(sm.load());
  ctrl.applyInitialSettingsIfLoaded();
  QVERIFY(std::abs(ctrl.masterGainL() - 0.65) < 1e-6);
  QVERIFY(std::abs(ctrl.masterGainR() - 0.85) < 1e-6);
  QVERIFY(std::abs(ctrl.masterBalance() - (-0.35)) < 1e-6);
  QVERIFY(std::abs(ctrl.getDeckLevelMatchDb(QStringLiteral("A")) - (-3.5)) <
          1e-6);
  QVERIFY(std::abs(ctrl.getDeckLevelMatchDb(QStringLiteral("B")) - 4.2) < 1e-6);
  QVERIFY(std::abs(ctrl.getDeckLevelMatchDb(QStringLiteral("C")) - (-1.0)) <
          1e-6);
  QVERIFY(std::abs(ctrl.getDeckLevelMatchDb(QStringLiteral("D")) - 2.5) < 1e-6);

  // Empty-deck session save/restore must also preserve Deck Trim
  const QString sessPath = m_tempDir->path() + "/empty_deck_trim_session.json";
  QVERIFY(ctrl.saveSessionState(sessPath));
  ctrl.setDeckLevelMatchDb(QStringLiteral("A"), 0.0);
  ctrl.setDeckLevelMatchDb(QStringLiteral("D"), 0.0);
  QVERIFY(ctrl.restoreSessionState(sessPath));
  QVERIFY(std::abs(ctrl.getDeckLevelMatchDb(QStringLiteral("A")) - (-3.5)) <
          1e-6);
  QVERIFY(std::abs(ctrl.getDeckLevelMatchDb(QStringLiteral("D")) - 2.5) < 1e-6);

  // Corrupt JSON fallback safety
  {
    QFile badFile(cfgPath);
    QVERIFY(badFile.open(QIODevice::WriteOnly | QIODevice::Truncate));
    badFile.write("{ invalid json");
    badFile.close();
  }
  QVERIFY(!sm.load());
  QVERIFY(!sm.lastError().isEmpty());
  QCOMPARE(sm.audioBufferFrames(), 256);

  sm.resetForTesting();
  // Restore controller defaults so subsequent tests remain clean
  QVERIFY(ctrl.selectOutputDevice(QStringLiteral("default")));
  QVERIFY(ctrl.setOutputBufferFrames(256));
  ctrl.setOutputPcmFormat(QStringLiteral("F32LE"));
  ctrl.setLiveDitherEnabled(true);
  QVERIFY(ctrl.setFixedGraphSampleRate(48000.0));
  ctrl.setListeningPreset(QStringLiteral("Monitor Flat"));
  ctrl.setExternalInsertPosition(4);
  ctrl.setExternalInsertDisconnectPolicy(0);
  ctrl.setMasterGain(1.0);
  ctrl.setMasterBalance(0.0);
  for (const QString &did : {QStringLiteral("A"), QStringLiteral("B"),
                             QStringLiteral("C"), QStringLiteral("D")}) {
    ctrl.setDeckLevelMatchDb(did, 0.0);
  }
}

void TestOutputDeviceUi::testDeckStateContractFolderSessionAndSeek() {
  const QString folderDir = m_tempDir->path() + "/folder_session_test";
  QVERIFY(QDir().mkpath(folderDir));

  for (int i = 1; i <= 2; ++i) {
    QProcess ff;
    ff.start("ffmpeg",
             {"-y", "-f", "lavfi", "-i", "sine=frequency=440:duration=0.6",
              "-ar", "48000", "-ac", "2",
              QString("%1/0%2_track.wav").arg(folderDir).arg(i)});
    QVERIFY(ff.waitForFinished(10000) && ff.exitCode() == 0);
  }

  auto &ctrl = EngineController::instance();
  // Calls 2-arg form (using default empty QStringList fileNames) as fixed for
  // QML
  QVERIFY(ctrl.startFolderSession(QStringLiteral("A"), folderDir));

  QVariantMap st = ctrl.getDeckState(QStringLiteral("A"));
  QVERIFY(st.contains(QStringLiteral("playhead")));
  QVERIFY(st.contains(QStringLiteral("positionFrames")));
  QVERIFY(st.contains(QStringLiteral("playing")));
  QVERIFY(st.contains(QStringLiteral("fileName")));
  QVERIFY(st.contains(QStringLiteral("hasError")));
  QCOMPARE(st.value(QStringLiteral("folderActive")).toBool(), true);
  QCOMPARE(st.value(QStringLiteral("folderTotalTracks")).toInt(), 2);
  QCOMPARE(st.value(QStringLiteral("playing")).toBool(), false);
  QCOMPARE(st.value(QStringLiteral("hasError")).toBool(), false);
  QCOMPARE(st.value(QStringLiteral("fileName")).toString(),
           QStringLiteral("01_track.wav"));
  QCOMPARE(st.value(QStringLiteral("playhead")).toLongLong(),
           st.value(QStringLiteral("positionFrames")).toLongLong());

  ctrl.seek(QStringLiteral("A"), 12000);
  QVariantMap stAfter = ctrl.getDeckState(QStringLiteral("A"));
  QCOMPARE(stAfter.value(QStringLiteral("playhead")).toLongLong(), 12000);
  QCOMPARE(stAfter.value(QStringLiteral("positionFrames")).toLongLong(), 12000);

  // Advance Folder Session to track 2 and verify waveform extraction triggers &
  // completes
  QVERIFY(ctrl.advanceFolderNext(QStringLiteral("A")));
  QVariantMap stTrack2 = ctrl.getDeckState(QStringLiteral("A"));
  QCOMPARE(stTrack2.value(QStringLiteral("fileName")).toString(),
           QStringLiteral("02_track.wav"));
  QCOMPARE(stTrack2.value(QStringLiteral("folderCurrentIndex")).toInt(), 1);
  QTRY_VERIFY_WITH_TIMEOUT(ctrl.getDeckWaveformPeaks(QStringLiteral("A"), 128)
                               .value(QStringLiteral("ready"))
                               .toBool(),
                           5000);
  const QVariantMap peaks2 =
      ctrl.getDeckWaveformPeaks(QStringLiteral("A"), 128);
  QCOMPARE(peaks2.value(QStringLiteral("rmsL")).toList().size(), 128);
  QCOMPARE(peaks2.value(QStringLiteral("rmsR")).toList().size(), 128);
  const QVariantMap stLufs = ctrl.getDeckState(QStringLiteral("A"));
  QVERIFY(stLufs.value(QStringLiteral("lufsReady")).toBool());
  QVERIFY(stLufs.value(QStringLiteral("hasLufs")).toBool());
  QVERIFY(stLufs.value(QStringLiteral("integratedLufs")).toDouble() > -40.0);

  // Verify PEQ / GEQ response curves update live even while DSP node starts
  // bypassed
  QVERIFY(ctrl.isDspNodeBypassed(QStringLiteral("PEQ")));
  ctrl.setPeqBand(false, 8, 1000.0, 6.0, 1.0, 0, true);
  const QVariantList peqCurve = ctrl.getPeqCurve(false, 120);
  double maxPeqDb = -99.0;
  for (const QVariant &ptVar : peqCurve) {
    maxPeqDb = std::max(maxPeqDb,
                        ptVar.toMap().value(QStringLiteral("db")).toDouble());
  }
  QVERIFY2(
      maxPeqDb > 4.5,
      qPrintable(QString("Expected PEQ curve > 4.5 dB, got %1").arg(maxPeqDb)));
  ctrl.setPeqBand(false, 8, 1000.0, 0.0, 1.0, 0, true);
}

void TestOutputDeviceUi::testWorkspaceViewDeckSelectionLockAndFolderDiscard() {
  auto &ws = WorkspaceManager::instance();
  const QString wsDir = m_tempDir->path() + "/ws_deck_load_test";
  const QString srcDir = m_tempDir->path() + "/ws_deck_load_src";
  const QString fldDir = m_tempDir->path() + "/ws_folder_b_src";
  QVERIFY(QDir().mkpath(wsDir));
  QVERIFY(QDir().mkpath(srcDir));
  QVERIFY(QDir().mkpath(fldDir));

  const QString wsWavSrc = srcDir + "/ws_master.wav";
  const QString fldWav1 = fldDir + "/f1.wav";
  const QString fldWav2 = fldDir + "/f2.wav";
  for (const QString &p : {wsWavSrc, fldWav1, fldWav2}) {
    QProcess ff;
    ff.start("ffmpeg",
             {"-y", "-f", "lavfi", "-i", "sine=frequency=440:duration=0.3",
              "-ar", "48000", "-ac", "2", p});
    QVERIFY(ff.waitForFinished(10000) && ff.exitCode() == 0);
  }

  QString wsErr;
  QVERIFY(ws.canOpenWorkspaceInSession());
  QVERIFY2(ws.registerAndOpenWorkspace(wsDir, wsErr), qPrintable(wsErr));
  QVERIFY(!ws.canOpenWorkspaceInSession());
  const QVariantMap impRes = ws.importFileFromUi(wsWavSrc, QString());
  QCOMPARE(impRes.value(QStringLiteral("status")).toInt(), 0);

  auto &ctrl = EngineController::instance();
  ctrl.setDeckLocked(QStringLiteral("C"), true);
  QVERIFY(ctrl.startFolderSession(QStringLiteral("B"), fldDir));
  QVERIFY(ctrl.getDeckState(QStringLiteral("B"))
              .value(QStringLiteral("folderActive"))
              .toBool());

  const QUrl wsViewUrl = QUrl::fromLocalFile(
      QStringLiteral(DESK32_SOURCE_DIR "/qml/views/WorkspaceView.qml"));
  QQmlComponent comp(m_qmlEngine.get(), wsViewUrl);
  if (comp.isError())
    qWarning() << comp.errors();
  QVERIFY2(comp.status() == QQmlComponent::Ready,
           qPrintable(comp.errorString()));

  std::unique_ptr<QObject> wsView(comp.create());
  QVERIFY2(wsView != nullptr, qPrintable(comp.errorString()));

  // 1. Locked Deck C cannot be selected and exposes explicit lock rejection
  // reason
  wsView->setProperty("targetDeckId", QStringLiteral("A"));
  QVERIFY(QMetaObject::invokeMethod(wsView.get(), "selectTargetDeck",
                                    Q_ARG(QVariant, QStringLiteral("C"))));
  QCOMPARE(wsView->property("targetDeckId").toString(), QStringLiteral("A"));
  QVERIFY(!wsView->property("lockRejectedMsg").toString().isEmpty());

  // Even if targetDeckId were C directly, loading rejects safely with reason
  wsView->setProperty("targetDeckId", QStringLiteral("C"));
  QVariant loadLockedOk;
  QVERIFY(QMetaObject::invokeMethod(
      wsView.get(), "loadTrackRelToTargetDeck",
      Q_RETURN_ARG(QVariant, loadLockedOk),
      Q_ARG(QVariant, QStringLiteral("ws_master.wav"))));
  QCOMPARE(loadLockedOk.toBool(), false);
  QVERIFY(!wsView->property("lockRejectedMsg").toString().isEmpty());

  // 2. Selecting Folder Session Deck B and loading terminates/discards session
  // + sets visible screen notice
  QVERIFY(QMetaObject::invokeMethod(wsView.get(), "selectTargetDeck",
                                    Q_ARG(QVariant, QStringLiteral("B"))));
  QCOMPARE(wsView->property("targetDeckId").toString(), QStringLiteral("B"));
  QSignalSpy endSpy(&ctrl, &EngineController::folderSessionEnded);
  QVariant loadBOk;
  QVERIFY(QMetaObject::invokeMethod(
      wsView.get(), "loadTrackRelToTargetDeck", Q_RETURN_ARG(QVariant, loadBOk),
      Q_ARG(QVariant, QStringLiteral("ws_master.wav"))));
  QCOMPARE(loadBOk.toBool(), true);
  QCOMPARE(endSpy.count(), 1);
  QCOMPARE(endSpy.takeFirst()[1].toString(), QStringLiteral("track_replaced"));
  QCOMPARE(ctrl.getDeckState(QStringLiteral("B"))
               .value(QStringLiteral("folderActive"))
               .toBool(),
           false);
  const QVariantMap discarded =
      wsView->property("sessionDiscardedInfo").toMap();
  QCOMPARE(discarded.value(QStringLiteral("deckId")).toString(),
           QStringLiteral("B"));
  QCOMPARE(discarded.value(QStringLiteral("totalTracks")).toInt(), 2);
  QVERIFY(wsView->property("statusNotice")
              .toString()
              .contains(QStringLiteral("discarded"), Qt::CaseInsensitive));

  // 3. Loading a symbolic link through WorkspaceView exposes symlink rejection
  // reason & code 1004 on screen
  const QString wsSymWav = wsDir + QStringLiteral("/sym_rejected.wav");
  QVERIFY(::symlink(wsWavSrc.toUtf8().constData(),
                    wsSymWav.toUtf8().constData()) == 0);
  QVariant loadSymOk;
  QVERIFY(QMetaObject::invokeMethod(
      wsView.get(), "loadTrackRelToTargetDeck",
      Q_RETURN_ARG(QVariant, loadSymOk),
      Q_ARG(QVariant, QStringLiteral("sym_rejected.wav"))));
  QCOMPARE(loadSymOk.toBool(), false);
  QVERIFY(wsView->property("statusNotice")
              .toString()
              .contains(QStringLiteral("symbolic link"), Qt::CaseInsensitive));
  QVERIFY(wsView->property("statusNotice")
              .toString()
              .contains(QStringLiteral("1004")));
  QFile::remove(wsSymWav);

  ctrl.setDeckLocked(QStringLiteral("C"), false);
  ws.resetForTesting();
}

void TestOutputDeviceUi::testWavPackFolderSessionAndWorkspaceFolderImport() {
  const QString wvDir = m_tempDir->path() + QStringLiteral("/wv_filter_test");
  QVERIFY(QDir().mkpath(wvDir));

  const QStringList wvNames = {QStringLiteral("01_track.wv"),
                               QStringLiteral("02_TRACK.WV")};
  for (const QString &name : wvNames) {
    QProcess ff;
    ff.start(QStringLiteral("ffmpeg"),
             {QStringLiteral("-y"), QStringLiteral("-f"),
              QStringLiteral("lavfi"), QStringLiteral("-i"),
              QStringLiteral("sine=frequency=440:sample_rate=44100:duration=1"),
              QStringLiteral("-ac"), QStringLiteral("2"), QStringLiteral("-af"),
              QStringLiteral("asetnsamples=n=22050:p=0"),
              QStringLiteral("-c:a"), QStringLiteral("wavpack"),
              wvDir + QStringLiteral("/") + name});
    QVERIFY2(ff.waitForFinished(10000) && ff.exitCode() == 0,
             qPrintable(QString::fromUtf8(ff.readAllStandardError())));
  }

  // 1. Folder Session enumeration via EngineController::startFolderSession
  // (empty fileNames -> nameFilters)
  auto &ctrl = EngineController::instance();
  QVERIFY(ctrl.startFolderSession(QStringLiteral("A"), wvDir));
  const QVariantMap st1 = ctrl.getDeckState(QStringLiteral("A"));
  QCOMPARE(st1.value(QStringLiteral("folderActive")).toBool(), true);
  QCOMPARE(st1.value(QStringLiteral("folderTotalTracks")).toInt(), 2);
  QCOMPARE(st1.value(QStringLiteral("fileName")).toString(),
           QStringLiteral("01_track.wv"));
  QCOMPARE(st1.value(QStringLiteral("hasError")).toBool(), false);

  QVERIFY(ctrl.advanceFolderNext(QStringLiteral("A")));
  const QVariantMap st2 = ctrl.getDeckState(QStringLiteral("A"));
  QCOMPARE(st2.value(QStringLiteral("fileName")).toString(),
           QStringLiteral("02_TRACK.WV"));
  QCOMPARE(st2.value(QStringLiteral("folderCurrentIndex")).toInt(), 1);
  QCOMPARE(st2.value(QStringLiteral("hasError")).toBool(), false);

  // 2. Workspace batch folder import includes both .wv and .WV without skipping
  const QString cfgPath = m_tempDir->path() + QStringLiteral("/ws_wv_cfg.json");
  const QString wsDir = m_tempDir->path() + QStringLiteral("/ws_wv_open");
  QVERIFY(QDir().mkpath(wsDir));

  auto &ws = WorkspaceManager::instance();
  ws.resetForTesting();
  ws.setConfigFilePathForTesting(cfgPath);
  QVERIFY(ws.registerAndOpenWorkspaceFromUi(wsDir));

  const QVariantList folderRes = ws.importFolderFromUi(wvDir, QString());
  QCOMPARE(folderRes.size(), 2);
  for (const QVariant &item : folderRes) {
    const QVariantMap m = item.toMap();
    QVERIFY2(
        m.value(QStringLiteral("status")).toInt() == 0,
        qPrintable(QString("status=%1 msg=%2")
                       .arg(m.value(QStringLiteral("status")).toInt())
                       .arg(m.value(QStringLiteral("message")).toString())));
    QVERIFY(QFile::exists(m.value(QStringLiteral("destPath")).toString()));
  }
  QVERIFY(QFile::exists(wsDir + QStringLiteral("/wv_filter_test/01_track.wv")));
  QVERIFY(QFile::exists(wsDir + QStringLiteral("/wv_filter_test/02_TRACK.WV")));

  ws.resetForTesting();
}

void TestOutputDeviceUi::testFormatSupportAlignmentAndAacRejectionAllPaths() {
  namespace ErrorCode = desk32::core::log::ErrorCode;
  using desk32::engine::session::FolderSession;

  // 1. Extension filter alignment: AIFF (.aif/.aiff) supported; AAC/DSD/WMA
  // excluded
  QVERIFY(FolderSession::isSupportedAudioExtension(QStringLiteral("aif")));
  QVERIFY(FolderSession::isSupportedAudioExtension(QStringLiteral("aiff")));
  QVERIFY(FolderSession::isSupportedAudioExtension(QStringLiteral("m4a")));
  QVERIFY(FolderSession::isSupportedAudioExtension(QStringLiteral("wv")));
  QVERIFY(!FolderSession::isSupportedAudioExtension(QStringLiteral("aac")));
  QVERIFY(!FolderSession::isSupportedAudioExtension(QStringLiteral("dsf")));
  QVERIFY(!FolderSession::isSupportedAudioExtension(QStringLiteral("dff")));
  QVERIFY(!FolderSession::isSupportedAudioExtension(QStringLiteral("wma")));

  auto runFfmpeg = [](const QStringList &args) -> bool {
    QProcess ff;
    ff.start(QStringLiteral("ffmpeg"), args);
    return ff.waitForFinished(15000) && ff.exitCode() == 0;
  };

  const QString fmtDir =
      m_tempDir->path() + QStringLiteral("/fmt_alignment_test");
  QVERIFY(QDir().mkpath(fmtDir));

  const QString aifTrack = fmtDir + QStringLiteral("/01_track.aif");
  const QString aiffTrack = fmtDir + QStringLiteral("/02_track.aiff");
  const QString alacTrack = fmtDir + QStringLiteral("/03_alac.m4a");
  const QString ignoredAac = fmtDir + QStringLiteral("/04_ignored.aac");
  const QString ignoredDsf = fmtDir + QStringLiteral("/05_ignored.dsf");
  const QString ignoredDff = fmtDir + QStringLiteral("/06_ignored.dff");
  const QString ignoredWma = fmtDir + QStringLiteral("/07_ignored.wma");

  QVERIFY(runFfmpeg(
      {QStringLiteral("-y"), QStringLiteral("-v"), QStringLiteral("quiet"),
       QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
       QStringLiteral("sine=frequency=440:sample_rate=48000:duration=0.4"),
       QStringLiteral("-ac"), QStringLiteral("2"), QStringLiteral("-c:a"),
       QStringLiteral("pcm_s16be"), aiffTrack}));
  QVERIFY(QFile::copy(aiffTrack, aifTrack));
  QVERIFY(
      runFfmpeg({QStringLiteral("-y"), QStringLiteral("-v"),
                 QStringLiteral("quiet"), QStringLiteral("-i"), aiffTrack,
                 QStringLiteral("-c:a"), QStringLiteral("alac"), alacTrack}));
  QVERIFY(
      runFfmpeg({QStringLiteral("-y"), QStringLiteral("-v"),
                 QStringLiteral("quiet"), QStringLiteral("-i"), aiffTrack,
                 QStringLiteral("-c:a"), QStringLiteral("aac"),
                 QStringLiteral("-f"), QStringLiteral("adts"), ignoredAac}));
  for (const QString &dummy : {ignoredDsf, ignoredDff, ignoredWma}) {
    QFile f(dummy);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("DUMMY");
  }

  // 2. Folder Session enumerates .aif, .aiff, .m4a (ALAC) and ignores
  // .aac/.dsf/.dff/.wma
  auto &ctrl = EngineController::instance();
  QVERIFY(ctrl.startFolderSession(QStringLiteral("A"), fmtDir));
  const QVariantMap st = ctrl.getDeckState(QStringLiteral("A"));
  QCOMPARE(st.value(QStringLiteral("folderTotalTracks")).toInt(), 3);
  QCOMPARE(st.value(QStringLiteral("fileName")).toString(),
           QStringLiteral("01_track.aif"));
  QVERIFY(ctrl.advanceFolderNext(QStringLiteral("A")));
  QCOMPARE(ctrl.getDeckState(QStringLiteral("A"))
               .value(QStringLiteral("fileName"))
               .toString(),
           QStringLiteral("02_track.aiff"));
  QVERIFY(ctrl.advanceFolderNext(QStringLiteral("A")));
  QCOMPARE(ctrl.getDeckState(QStringLiteral("A"))
               .value(QStringLiteral("fileName"))
               .toString(),
           QStringLiteral("03_alac.m4a"));
  ctrl.stop(QStringLiteral("A"));

  // 3. Workspace single-file and folder import: accepts .aif/.aiff/ALAC .m4a;
  // ignores .aac/.dsf/.dff/.wma
  const QString cfgPath =
      m_tempDir->path() + QStringLiteral("/ws_fmt_cfg.json");
  const QString wsDir = m_tempDir->path() + QStringLiteral("/ws_fmt_open");
  QVERIFY(QDir().mkpath(wsDir));
  auto &ws = WorkspaceManager::instance();
  ws.resetForTesting();
  ws.setConfigFilePathForTesting(cfgPath);
  QVERIFY(ws.registerAndOpenWorkspaceFromUi(wsDir));

  const QVariantList folderRes = ws.importFolderFromUi(fmtDir, QString());
  QCOMPARE(folderRes.size(), 7);
  int fmtImported = 0, fmtExcluded = 0;
  for (const QVariant &item : folderRes) {
    const int itemStatus = item.toMap().value(QStringLiteral("status")).toInt();
    if (itemStatus == 0)
      ++fmtImported;
    else if (itemStatus == 4)
      ++fmtExcluded;
  }
  QCOMPARE(fmtImported, 3);
  QCOMPARE(fmtExcluded, 4);
  QVERIFY(QFile::exists(wsDir +
                        QStringLiteral("/fmt_alignment_test/01_track.aif")));
  QVERIFY(QFile::exists(wsDir +
                        QStringLiteral("/fmt_alignment_test/02_track.aiff")));
  QVERIFY(
      QFile::exists(wsDir + QStringLiteral("/fmt_alignment_test/03_alac.m4a")));
  QVERIFY(!QFile::exists(wsDir +
                         QStringLiteral("/fmt_alignment_test/04_ignored.aac")));
  QVERIFY(!QFile::exists(wsDir +
                         QStringLiteral("/fmt_alignment_test/05_ignored.dsf")));
  QVERIFY(!QFile::exists(wsDir +
                         QStringLiteral("/fmt_alignment_test/06_ignored.dff")));
  QVERIFY(!QFile::exists(wsDir +
                         QStringLiteral("/fmt_alignment_test/07_ignored.wma")));

  // 4. Folder Session hitting AAC .m4a mid-session stops without skipping and
  // reports Error 1006
  const QString midAacDir = wsDir + QStringLiteral("/mid_aac_session");
  QVERIFY(QDir().mkpath(midAacDir));
  const QString t1 = midAacDir + QStringLiteral("/01_ok.aiff");
  const QString t2 = midAacDir + QStringLiteral("/02_aac.m4a");
  const QString t3 = midAacDir + QStringLiteral("/03_after.aiff");
  QVERIFY(QFile::copy(aiffTrack, t1));
  QVERIFY(runFfmpeg({QStringLiteral("-y"), QStringLiteral("-v"),
                     QStringLiteral("quiet"), QStringLiteral("-i"), aiffTrack,
                     QStringLiteral("-c:a"), QStringLiteral("aac"), t2}));
  QVERIFY(QFile::copy(aiffTrack, t3));

  QSignalSpy failSpy(&ctrl, &EngineController::deckLoadFailed);
  QVERIFY(ctrl.startFolderSession(QStringLiteral("B"), midAacDir));
  QCOMPARE(ctrl.getDeckState(QStringLiteral("B"))
               .value(QStringLiteral("fileName"))
               .toString(),
           QStringLiteral("01_ok.aiff"));
  // Attempting to advance into 02_aac.m4a must stop the session (NOT skip to
  // 03_after.aiff)
  QVERIFY(!ctrl.advanceFolderNext(QStringLiteral("B")));
  QCOMPARE(ctrl.getDeckState(QStringLiteral("B"))
               .value(QStringLiteral("folderActive"))
               .toBool(),
           false);
  QCOMPARE(ctrl.lastTrackLoadErrorCode(), ErrorCode::TrackAacCodecRejected);
  QVERIFY(ctrl.lastTrackLoadError().contains(QStringLiteral("AAC"),
                                             Qt::CaseInsensitive));
  QVERIFY(ctrl.lastTrackLoadError().contains(QStringLiteral("02_aac.m4a")));
  QVERIFY(!failSpy.isEmpty());
  QCOMPARE(failSpy.last().at(2).toInt(), ErrorCode::TrackAacCodecRejected);

  // 5. Folder Session starting directly on AAC .m4a fails with Error 1006
  const QString initAacDir = wsDir + QStringLiteral("/init_aac_session");
  QVERIFY(QDir().mkpath(initAacDir));
  QVERIFY(QFile::copy(t2, initAacDir + QStringLiteral("/01_aac.m4a")));
  QVERIFY(!ctrl.startFolderSession(QStringLiteral("B"), initAacDir));
  QCOMPARE(ctrl.lastTrackLoadErrorCode(), ErrorCode::TrackAacCodecRejected);
  QVERIFY(ctrl.lastTrackLoadError().contains(QStringLiteral("AAC"),
                                             Qt::CaseInsensitive));

  // 6. RenderEngine rejects AAC .m4a input with Error 1006 and succeeds on ALAC
  // .m4a
  {
    RenderEngine renderEng;
    renderEng.setDatabasePath(m_tempDir->path() +
                              QStringLiteral("/render_aac_test.sqlite"));
    renderEng.setWorkspacePath(wsDir);
    desk32::engine::render::RenderSettings rs;
    rs.outputFormat = desk32::engine::render::RenderOutputFormat::Wav;
    rs.bitDepth = desk32::engine::render::RenderBitDepth::Int24;
    rs.enableMasterDsp = false;

    QVERIFY(!renderEng.enqueueTrackRender(t2, rs).isEmpty());
    QElapsedTimer timer;
    timer.start();
    while (!renderEng.isIdle() && timer.elapsed() < 15000) {
      QTest::qWait(10);
    }
    const auto aacInfo = renderEng.currentTaskInfo();
    QCOMPARE(aacInfo.status, desk32::engine::render::RenderStatus::Failed);
    QVERIFY(aacInfo.errorMessage.contains(QStringLiteral("AAC"),
                                          Qt::CaseInsensitive));
    QVERIFY(aacInfo.errorMessage.contains(
        QString::number(ErrorCode::TrackAacCodecRejected)));

    // ALAC .m4a renders cleanly
    const QString alacInWs =
        wsDir + QStringLiteral("/fmt_alignment_test/03_alac.m4a");
    QVERIFY(!renderEng.enqueueTrackRender(alacInWs, rs).isEmpty());
    timer.restart();
    while (!renderEng.isIdle() && timer.elapsed() < 15000) {
      QTest::qWait(10);
    }
    const auto alacInfo = renderEng.currentTaskInfo();
    QCOMPARE(alacInfo.status, desk32::engine::render::RenderStatus::Completed);
    renderEng.stop();
  }

  ws.resetForTesting();
}

void TestOutputDeviceUi::testWmaAndDsdCodecRejectionAllPaths() {
  namespace ErrorCode = desk32::core::log::ErrorCode;

  const QString cfgPath =
      m_tempDir->path() + QStringLiteral("/wma_dsd_ws_cfg.json");
  const QString wsDir = m_tempDir->path() + QStringLiteral("/wma_dsd_ws");
  const QString srcDir = m_tempDir->path() + QStringLiteral("/wma_dsd_src");
  QVERIFY(QDir().mkpath(wsDir));
  QVERIFY(QDir().mkpath(srcDir));

  auto &ws = WorkspaceManager::instance();
  ws.resetForTesting();
  ws.setConfigFilePathForTesting(cfgPath);
  QVERIFY(ws.registerAndOpenWorkspaceFromUi(wsDir));

  auto runFfmpeg = [](const QStringList &args) -> bool {
    QProcess ff;
    ff.start(QStringLiteral("ffmpeg"), args);
    return ff.waitForFinished(15000) && ff.exitCode() == 0;
  };

  auto writeDsf = [](const QString &path) -> bool {
    constexpr uint32_t kBlockSize = 4096;
    constexpr uint64_t kDataBytes = kBlockSize * 2ULL;
    constexpr uint64_t kTotalSize = 28ULL + 52ULL + 12ULL + kDataBytes;
    QByteArray buf;
    auto appendU32 = [&](uint32_t v) {
      for (int i = 0; i < 4; ++i)
        buf.append(static_cast<char>((v >> (8 * i)) & 0xFF));
    };
    auto appendU64 = [&](uint64_t v) {
      for (int i = 0; i < 8; ++i)
        buf.append(static_cast<char>((v >> (8 * i)) & 0xFF));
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
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(buf) == buf.size();
  };

  const QString wavTrack = srcDir + QStringLiteral("/base.wav");
  const QString aiffTrack = srcDir + QStringLiteral("/ok.aiff");
  const QString realWma = srcDir + QStringLiteral("/real_wma.wma");
  const QString realDsf = srcDir + QStringLiteral("/real_dsd64.dsf");
  const QString spoofWma = srcDir + QStringLiteral("/spoof_wma.wav");
  const QString spoofDsd = srcDir + QStringLiteral("/spoof_dsd.wav");
  QVERIFY(runFfmpeg(
      {QStringLiteral("-y"), QStringLiteral("-v"), QStringLiteral("quiet"),
       QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
       QStringLiteral("sine=frequency=440:sample_rate=48000:duration=0.3"),
       QStringLiteral("-ac"), QStringLiteral("2"), QStringLiteral("-c:a"),
       QStringLiteral("pcm_s16le"), wavTrack}));
  QVERIFY(runFfmpeg(
      {QStringLiteral("-y"), QStringLiteral("-v"), QStringLiteral("quiet"),
       QStringLiteral("-i"), wavTrack, QStringLiteral("-c:a"),
       QStringLiteral("pcm_s16be"), aiffTrack}));
  QVERIFY(runFfmpeg(
      {QStringLiteral("-y"), QStringLiteral("-v"), QStringLiteral("quiet"),
       QStringLiteral("-i"), wavTrack, QStringLiteral("-c:a"),
       QStringLiteral("wmav2"), realWma}));
  QVERIFY(writeDsf(realDsf));
  QVERIFY(QFile::copy(realWma, spoofWma));
  QVERIFY(QFile::copy(realDsf, spoofDsd));

  auto &ctrl = EngineController::instance();
  QSignalSpy failSpy(&ctrl, &EngineController::deckLoadFailed);

  // 1. Direct Deck Load via All Files (*) + extension-spoofed files -> 1007 / 1008
  for (const QString &wmaPath : {realWma, spoofWma}) {
    failSpy.clear();
    QVERIFY(!ctrl.loadTrack(QStringLiteral("A"), wmaPath));
    QCOMPARE(ctrl.lastTrackLoadErrorCode(), ErrorCode::TrackWmaCodecRejected);
    QVERIFY(ctrl.lastTrackLoadError().contains(QStringLiteral("WMA")));
    QVERIFY(ctrl.lastTrackLoadError().contains(QStringLiteral("licensing policy"), Qt::CaseInsensitive));
    QCOMPARE(failSpy.count(), 1);
    QCOMPARE(failSpy.last().at(2).toInt(), ErrorCode::TrackWmaCodecRejected);
  }
  for (const QString &dsdPath : {realDsf, spoofDsd}) {
    failSpy.clear();
    QVERIFY(!ctrl.loadTrack(QStringLiteral("A"), dsdPath));
    QCOMPARE(ctrl.lastTrackLoadErrorCode(), ErrorCode::TrackDsdCodecRejected);
    QVERIFY(ctrl.lastTrackLoadError().contains(QStringLiteral("DSD")));
    QVERIFY(!ctrl.lastTrackLoadError().contains(QStringLiteral("licensing policy"), Qt::CaseInsensitive));
    QCOMPARE(failSpy.count(), 1);
    QCOMPARE(failSpy.last().at(2).toInt(), ErrorCode::TrackDsdCodecRejected);
  }

  // 2. Folder Session hitting extension-spoofed WMA/DSD mid-session stops without skipping
  const QString midWmaDir = wsDir + QStringLiteral("/mid_wma_session");
  QVERIFY(QDir().mkpath(midWmaDir));
  QVERIFY(QFile::copy(aiffTrack, midWmaDir + QStringLiteral("/01_ok.aiff")));
  QVERIFY(QFile::copy(spoofWma, midWmaDir + QStringLiteral("/02_spoof_wma.wav")));
  QVERIFY(QFile::copy(aiffTrack, midWmaDir + QStringLiteral("/03_after.aiff")));

  QVERIFY(ctrl.startFolderSession(QStringLiteral("B"), midWmaDir));
  QVERIFY(!ctrl.advanceFolderNext(QStringLiteral("B")));
  QCOMPARE(ctrl.getDeckState(QStringLiteral("B")).value(QStringLiteral("folderActive")).toBool(), false);
  QCOMPARE(ctrl.lastTrackLoadErrorCode(), ErrorCode::TrackWmaCodecRejected);
  QVERIFY(ctrl.lastTrackLoadError().contains(QStringLiteral("WMA")));
  QVERIFY(ctrl.lastTrackLoadError().contains(QStringLiteral("02_spoof_wma.wav")));

  const QString midDsdDir = wsDir + QStringLiteral("/mid_dsd_session");
  QVERIFY(QDir().mkpath(midDsdDir));
  QVERIFY(QFile::copy(aiffTrack, midDsdDir + QStringLiteral("/01_ok.aiff")));
  QVERIFY(QFile::copy(spoofDsd, midDsdDir + QStringLiteral("/02_spoof_dsd.wav")));
  QVERIFY(QFile::copy(aiffTrack, midDsdDir + QStringLiteral("/03_after.aiff")));

  QVERIFY(ctrl.startFolderSession(QStringLiteral("B"), midDsdDir));
  QVERIFY(!ctrl.advanceFolderNext(QStringLiteral("B")));
  QCOMPARE(ctrl.getDeckState(QStringLiteral("B")).value(QStringLiteral("folderActive")).toBool(), false);
  QCOMPARE(ctrl.lastTrackLoadErrorCode(), ErrorCode::TrackDsdCodecRejected);
  QVERIFY(ctrl.lastTrackLoadError().contains(QStringLiteral("DSD")));
  QVERIFY(!ctrl.lastTrackLoadError().contains(QStringLiteral("licensing policy"), Qt::CaseInsensitive));
  QVERIFY(ctrl.lastTrackLoadError().contains(QStringLiteral("02_spoof_dsd.wav")));

  // 3. Initial folder track spoofed WMA/DSD -> StartSession Failed 1007 / 1008
  const QString initWmaDir = wsDir + QStringLiteral("/init_wma_session");
  QVERIFY(QDir().mkpath(initWmaDir));
  QVERIFY(QFile::copy(spoofWma, initWmaDir + QStringLiteral("/01_spoof_wma.wav")));
  QVERIFY(!ctrl.startFolderSession(QStringLiteral("B"), initWmaDir));
  QCOMPARE(ctrl.lastTrackLoadErrorCode(), ErrorCode::TrackWmaCodecRejected);

  const QString initDsdDir = wsDir + QStringLiteral("/init_dsd_session");
  QVERIFY(QDir().mkpath(initDsdDir));
  QVERIFY(QFile::copy(spoofDsd, initDsdDir + QStringLiteral("/01_spoof_dsd.wav")));
  QVERIFY(!ctrl.startFolderSession(QStringLiteral("B"), initDsdDir));
  QCOMPARE(ctrl.lastTrackLoadErrorCode(), ErrorCode::TrackDsdCodecRejected);

  // 4. WS single-file import (1007 / 1008) & folder import (spoofed -> Failed 1007/1008; .wma/.dsf -> Excluded)
  const auto impWma = ws.importFile(realWma);
  QCOMPARE(impWma.status, desk32::engine::workspace::ImportResultStatus::Failed);
  QVERIFY(impWma.message.contains(QString::number(ErrorCode::TrackWmaCodecRejected)));
  const auto impDsf = ws.importFile(realDsf);
  QCOMPARE(impDsf.status, desk32::engine::workspace::ImportResultStatus::Failed);
  QVERIFY(impDsf.message.contains(QString::number(ErrorCode::TrackDsdCodecRejected)));

  const QString wsImportDir = srcDir + QStringLiteral("/ws_spoof_folder");
  QVERIFY(QDir().mkpath(wsImportDir));
  QVERIFY(QFile::copy(aiffTrack, wsImportDir + QStringLiteral("/01_ok.aiff")));
  QVERIFY(QFile::copy(spoofWma, wsImportDir + QStringLiteral("/02_spoof_wma.wav")));
  QVERIFY(QFile::copy(spoofDsd, wsImportDir + QStringLiteral("/03_spoof_dsd.wav")));
  QVERIFY(QFile::copy(realWma, wsImportDir + QStringLiteral("/04_raw.wma")));
  QVERIFY(QFile::copy(realDsf, wsImportDir + QStringLiteral("/05_raw.dsf")));
  const QVariantList folderImpRes = ws.importFolderFromUi(wsImportDir, QString());
  QCOMPARE(folderImpRes.size(), 5);
  using desk32::engine::workspace::ImportResultStatus;
  int wsImported = 0, wsFailed = 0, wsExcl = 0;
  for (const QVariant &v : folderImpRes) {
    const int st = v.toMap().value(QStringLiteral("status")).toInt();
    if (st == static_cast<int>(ImportResultStatus::Imported)) ++wsImported;
    else if (st == static_cast<int>(ImportResultStatus::Failed)) ++wsFailed;
    else if (st == static_cast<int>(ImportResultStatus::ExcludedUnsupported)) ++wsExcl;
  }
  QCOMPARE(wsImported, 1);
  QCOMPARE(wsFailed, 2);
  QCOMPARE(wsExcl, 2);

  // 5. RenderEngine Preflight rejects Track & Album Render with WMA (1007) and DSD (1008)
  {
    RenderEngine renderEng;
    renderEng.setDatabasePath(m_tempDir->path() + QStringLiteral("/render_wma_dsd.sqlite"));
    renderEng.setWorkspacePath(wsDir);
    desk32::engine::render::RenderSettings rs;
    rs.outputFormat = desk32::engine::render::RenderOutputFormat::Wav;
    rs.bitDepth = desk32::engine::render::RenderBitDepth::Int24;
    rs.enableMasterDsp = false;

    for (const QString &wmaIn : {realWma, spoofWma}) {
      QVERIFY(!renderEng.enqueueTrackRender(wmaIn, rs).isEmpty());
      QElapsedTimer t;
      t.start();
      while (!renderEng.isIdle() && t.elapsed() < 15000) QTest::qWait(10);
      const auto info = renderEng.currentTaskInfo();
      QCOMPARE(info.status, desk32::engine::render::RenderStatus::Failed);
      QVERIFY(info.errorMessage.contains(QStringLiteral("WMA")));
      QVERIFY(info.errorMessage.contains(QString::number(ErrorCode::TrackWmaCodecRejected)));
    }
    for (const QString &dsdIn : {realDsf, spoofDsd}) {
      QVERIFY(!renderEng.enqueueTrackRender(dsdIn, rs).isEmpty());
      QElapsedTimer t;
      t.start();
      while (!renderEng.isIdle() && t.elapsed() < 15000) QTest::qWait(10);
      const auto info = renderEng.currentTaskInfo();
      QCOMPARE(info.status, desk32::engine::render::RenderStatus::Failed);
      QVERIFY(info.errorMessage.contains(QStringLiteral("DSD")));
      QVERIFY(!info.errorMessage.contains(QStringLiteral("licensing policy"), Qt::CaseInsensitive));
      QVERIFY(info.errorMessage.contains(QString::number(ErrorCode::TrackDsdCodecRejected)));
    }

    // Album Render hitting spoofed WMA / spoofed DSD fails at Preflight 1007 / 1008
    QVERIFY(!renderEng.enqueueAlbumRender(midWmaDir, rs).isEmpty());
    QElapsedTimer t;
    t.start();
    while (!renderEng.isIdle() && t.elapsed() < 15000) QTest::qWait(10);
    QCOMPARE(renderEng.currentTaskInfo().status, desk32::engine::render::RenderStatus::Failed);
    QVERIFY(renderEng.currentTaskInfo().errorMessage.contains(QString::number(ErrorCode::TrackWmaCodecRejected)));

    QVERIFY(!renderEng.enqueueAlbumRender(midDsdDir, rs).isEmpty());
    t.restart();
    while (!renderEng.isIdle() && t.elapsed() < 15000) QTest::qWait(10);
    QCOMPARE(renderEng.currentTaskInfo().status, desk32::engine::render::RenderStatus::Failed);
    QVERIFY(renderEng.currentTaskInfo().errorMessage.contains(QString::number(ErrorCode::TrackDsdCodecRejected)));

    renderEng.stop();
  }

  LogService::instance().flush();
  {
    desk32::core::log::LogFilter f;
    f.limit = 300;
    bool deckWmaLog = false, deckDsdLog = false;
    bool wsWmaLog = false, wsDsdLog = false;
    bool renderWmaLog = false, renderDsdLog = false;
    for (const auto &ev : LogService::instance().queryLogs(f)) {
      const QJsonObject det = QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson)).object();
      if (ev.errorCode == ErrorCode::TrackWmaCodecRejected &&
          det.value(QStringLiteral("reason")).toString() == QStringLiteral("wma_codec_rejected")) {
        if (ev.category == "Deck") deckWmaLog = true;
        if (ev.category == "Workspace") wsWmaLog = true;
        if (ev.category == "Render" && ev.operation == "Preflight") renderWmaLog = true;
      }
      if (ev.errorCode == ErrorCode::TrackDsdCodecRejected &&
          det.value(QStringLiteral("reason")).toString() == QStringLiteral("dsd_codec_rejected")) {
        if (ev.category == "Deck") deckDsdLog = true;
        if (ev.category == "Workspace") wsDsdLog = true;
        if (ev.category == "Render" && ev.operation == "Preflight") renderDsdLog = true;
      }
    }
    QVERIFY(deckWmaLog);
    QVERIFY(deckDsdLog);
    QVERIFY(wsWmaLog);
    QVERIFY(wsDsdLog);
    QVERIFY(renderWmaLog);
    QVERIFY(renderDsdLog);
  }

  ws.resetForTesting();
}

void TestOutputDeviceUi::testEnumerationExclusionAndEmptyFolderVisibility() {
  namespace ErrorCode = desk32::core::log::ErrorCode;
  using desk32::engine::session::FolderSession;

  // 1. Shared helper isKnownUnsupportedAudioExtension()
  QVERIFY(
      FolderSession::isKnownUnsupportedAudioExtension(QStringLiteral("aac")));
  QVERIFY(
      FolderSession::isKnownUnsupportedAudioExtension(QStringLiteral("wma")));
  QVERIFY(
      FolderSession::isKnownUnsupportedAudioExtension(QStringLiteral("dsf")));
  QVERIFY(
      FolderSession::isKnownUnsupportedAudioExtension(QStringLiteral("dff")));
  QVERIFY(
      !FolderSession::isKnownUnsupportedAudioExtension(QStringLiteral("txt")));
  QVERIFY(
      !FolderSession::isKnownUnsupportedAudioExtension(QStringLiteral("cue")));
  QVERIFY(
      !FolderSession::isKnownUnsupportedAudioExtension(QStringLiteral("flac")));
  QVERIFY(
      !FolderSession::isKnownUnsupportedAudioExtension(QStringLiteral("m4a")));

  auto runFfmpeg = [](const QStringList &args) -> bool {
    QProcess ff;
    ff.start(QStringLiteral("ffmpeg"), args);
    return ff.waitForFinished(15000) && ff.exitCode() == 0;
  };

  // Build 12-file mixed folder: 8 playable formats + AAC-in-.m4a + .aac + .wma
  // + .dsf + non-audio .txt
  const QString mixedDir = m_tempDir->path() + QStringLiteral("/mixed_12_dir");
  QVERIFY(QDir().mkpath(mixedDir));
  const QString baseWav = mixedDir + QStringLiteral("/01_base.wav");
  QVERIFY(runFfmpeg(
      {QStringLiteral("-y"), QStringLiteral("-v"), QStringLiteral("quiet"),
       QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
       QStringLiteral("sine=frequency=440:sample_rate=48000:duration=0.3"),
       QStringLiteral("-ac"), QStringLiteral("2"), QStringLiteral("-c:a"),
       QStringLiteral("pcm_s16le"), baseWav}));

  const std::vector<std::pair<QString, QStringList>> playableEncodes = {
      {QStringLiteral("02_track.flac"),
       {QStringLiteral("-c:a"), QStringLiteral("flac")}},
      {QStringLiteral("03_track.aiff"),
       {QStringLiteral("-c:a"), QStringLiteral("pcm_s16be")}},
      {QStringLiteral("04_track.mp3"),
       {QStringLiteral("-c:a"), QStringLiteral("libmp3lame")}},
      {QStringLiteral("05_track.ogg"),
       {QStringLiteral("-c:a"), QStringLiteral("libvorbis")}},
      {QStringLiteral("06_track.opus"),
       {QStringLiteral("-c:a"), QStringLiteral("libopus")}},
      {QStringLiteral("07_alac.m4a"),
       {QStringLiteral("-c:a"), QStringLiteral("alac")}},
      {QStringLiteral("08_track.wv"),
       {QStringLiteral("-c:a"), QStringLiteral("wavpack")}},
  };
  for (const auto &[name, codecArgs] : playableEncodes) {
    QStringList args = {QStringLiteral("-y"), QStringLiteral("-v"),
                        QStringLiteral("quiet"), QStringLiteral("-i"), baseWav};
    args.append(codecArgs);
    args.append(mixedDir + QStringLiteral("/") + name);
    QVERIFY2(runFfmpeg(args), qPrintable("ffmpeg failed for " + name));
  }
  const QString aacM4a = mixedDir + QStringLiteral("/09_aac.m4a");
  QVERIFY(runFfmpeg({QStringLiteral("-y"), QStringLiteral("-v"),
                     QStringLiteral("quiet"), QStringLiteral("-i"), baseWav,
                     QStringLiteral("-c:a"), QStringLiteral("aac"), aacM4a}));

  for (const QString &dummy :
       {mixedDir + QStringLiteral("/10_excl.aac"),
        mixedDir + QStringLiteral("/11_excl.WMA"),
        mixedDir + QStringLiteral("/12_excl.dsf"),
        mixedDir + QStringLiteral("/notes.txt"),
        mixedDir + QStringLiteral("/.desk32_internal.aac")}) {
    QFile f(dummy);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("DUMMY");
  }

  // 2. Folder Session on 12-file mixed folder: starts with 9 tracks, emits
  // folderSessionNotice + logs Warning (1043)
  auto &ctrl = EngineController::instance();
  QSignalSpy noticeSpy(&ctrl, &EngineController::folderSessionNotice);
  QVERIFY(ctrl.startFolderSession(QStringLiteral("A"), mixedDir));
  QCOMPARE(ctrl.getDeckState(QStringLiteral("A"))
               .value(QStringLiteral("folderTotalTracks"))
               .toInt(),
           9);
  QCOMPARE(noticeSpy.count(), 1);
  {
    const QList<QVariant> args = noticeSpy.takeFirst();
    QCOMPARE(args.at(0).toString(), QStringLiteral("A"));
    QCOMPARE(args.at(2).toInt(), ErrorCode::FolderSessionEnumerationExcluded);
    const QString msg = args.at(3).toString();
    QVERIFY(msg.contains(QStringLiteral("9")));
    QVERIFY(msg.contains(QStringLiteral("3")));
    QVERIFY(msg.contains(QStringLiteral("10_excl.aac")));
    QVERIFY(msg.contains(QStringLiteral("11_excl.WMA")));
    QVERIFY(msg.contains(QStringLiteral("12_excl.dsf")));
    QVERIFY(!msg.contains(QStringLiteral("notes.txt")));
  }
  ctrl.stop(QStringLiteral("A"));

  LogService::instance().flush();
  {
    desk32::core::log::LogFilter f;
    f.category = "FolderSession";
    f.limit = 100;
    const auto evs = LogService::instance().queryLogs(f);
    bool foundExclLog = false;
    bool foundStartWithCount = false;
    for (const auto &ev : evs) {
      if (ev.operation == "EnumerationExcluded" &&
          ev.target == mixedDir.toStdString() && ev.status == "Warning" &&
          ev.errorCode == ErrorCode::FolderSessionEnumerationExcluded) {
        const QJsonObject det =
            QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson))
                .object();
        QCOMPARE(det.value(QStringLiteral("excluded_count")).toInt(), 3);
        QCOMPARE(det.value(QStringLiteral("reason")).toString(),
                 QStringLiteral("unsupported_format"));
        const QJsonArray arr =
            det.value(QStringLiteral("excluded_files")).toArray();
        QCOMPARE(arr.size(), 3);
        foundExclLog = true;
      }
      if (ev.operation == "StartSession" &&
          ev.target == mixedDir.toStdString() && ev.status == "Success") {
        const QJsonObject det =
            QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson))
                .object();
        QCOMPARE(
            det.value(QStringLiteral("excluded_unsupported_count")).toInt(), 3);
        foundStartWithCount = true;
      }
    }
    QVERIFY(foundExclLog);
    QVERIFY(foundStartWithCount);
  }

  // 3. Clean folder (supported only + .txt): NO folderSessionNotice and NO
  // EnumerationExcluded log
  const QString cleanDir = m_tempDir->path() + QStringLiteral("/clean_dir");
  QVERIFY(QDir().mkpath(cleanDir));
  QVERIFY(QFile::copy(baseWav, cleanDir + QStringLiteral("/01_ok.wav")));
  {
    QFile f(cleanDir + QStringLiteral("/readme.txt"));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("text only");
  }
  noticeSpy.clear();
  QVERIFY(ctrl.startFolderSession(QStringLiteral("A"), cleanDir));
  QCOMPARE(noticeSpy.count(), 0);
  ctrl.stop(QStringLiteral("A"));
  LogService::instance().flush();
  {
    desk32::core::log::LogFilter f;
    f.category = "FolderSession";
    f.limit = 100;
    for (const auto &ev : LogService::instance().queryLogs(f)) {
      if (ev.operation == "EnumerationExcluded") {
        QVERIFY(ev.target != cleanDir.toStdString());
      }
    }
  }

  // 4. Folder Session with > 5 excluded files truncates preview list in UI
  // notice while logging all 7
  const QString manyExclDir =
      m_tempDir->path() + QStringLiteral("/many_excl_dir");
  QVERIFY(QDir().mkpath(manyExclDir));
  QVERIFY(QFile::copy(baseWav, manyExclDir + QStringLiteral("/01_ok.wav")));
  for (int i = 1; i <= 7; ++i) {
    QFile f(manyExclDir + QStringLiteral("/0%1_bad.dsf").arg(i));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("DSF");
  }
  QVERIFY(ctrl.startFolderSession(QStringLiteral("A"), manyExclDir));
  QCOMPARE(noticeSpy.count(), 1);
  {
    const QString msg = noticeSpy.takeFirst().at(3).toString();
    QVERIFY(msg.contains(QStringLiteral("7")));
    QVERIFY(msg.contains(QStringLiteral("01_bad.dsf")));
    QVERIFY(msg.contains(QStringLiteral("05_bad.dsf")));
    QVERIFY(!msg.contains(QStringLiteral("06_bad.dsf")));
    QVERIFY(msg.contains(QStringLiteral("2")));
  }
  ctrl.stop(QStringLiteral("A"));

  // 5. Empty / .txt-only & unsupported-only folders in Folder Session -> Error
  // 1044
  const QString emptyDir = m_tempDir->path() + QStringLiteral("/empty_txt_dir");
  QVERIFY(QDir().mkpath(emptyDir));
  {
    QFile f(emptyDir + QStringLiteral("/notes.txt"));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("hello");
  }
  QVERIFY(!ctrl.startFolderSession(QStringLiteral("A"), emptyDir));
  QCOMPARE(ctrl.lastTrackLoadErrorCode(),
           ErrorCode::FolderSessionNoSupportedAudioFiles);
  QVERIFY(ctrl.lastTrackLoadError().contains(
      QStringLiteral("no playable audio files"), Qt::CaseInsensitive));

  const QString unsupOnlyDir =
      m_tempDir->path() + QStringLiteral("/unsup_only_dir");
  QVERIFY(QDir().mkpath(unsupOnlyDir));
  for (const QString &name :
       {QStringLiteral("a.wma"), QStringLiteral("b.dff")}) {
    QFile f(unsupOnlyDir + QStringLiteral("/") + name);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("UNSUP");
  }
  QVERIFY(!ctrl.startFolderSession(QStringLiteral("A"), unsupOnlyDir));
  QCOMPARE(ctrl.lastTrackLoadErrorCode(),
           ErrorCode::FolderSessionNoSupportedAudioFiles);
  QVERIFY(ctrl.lastTrackLoadError().contains(QStringLiteral("2")));
  QVERIFY(ctrl.lastTrackLoadError().contains(
      QStringLiteral("unsupported format"), Qt::CaseInsensitive));

  LogService::instance().flush();
  {
    desk32::core::log::LogFilter f;
    f.category = "FolderSession";
    f.limit = 100;
    bool foundEmptyFail = false;
    bool foundUnsupFail = false;
    for (const auto &ev : LogService::instance().queryLogs(f)) {
      if (ev.operation == "StartSession" && ev.status == "Failed" &&
          ev.errorCode == ErrorCode::FolderSessionNoSupportedAudioFiles) {
        const QJsonObject det =
            QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson))
                .object();
        QCOMPARE(det.value(QStringLiteral("stage")).toString(),
                 QStringLiteral("enumeration"));
        QCOMPARE(det.value(QStringLiteral("reason")).toString(),
                 QStringLiteral("no_supported_audio_files"));
        if (ev.target == emptyDir.toStdString() &&
            det.value(QStringLiteral("excluded_unsupported_count")).toInt() ==
                0) {
          foundEmptyFail = true;
        }
        if (ev.target == unsupOnlyDir.toStdString() &&
            det.value(QStringLiteral("excluded_unsupported_count")).toInt() ==
                2) {
          foundUnsupFail = true;
        }
      }
    }
    QVERIFY(foundEmptyFail);
    QVERIFY(foundUnsupFail);
  }

  // 6. WS Folder Import: 12-file mixed folder, mixed-without-failure, empty,
  // and unsupported-only
  const QString cfgPath =
      m_tempDir->path() + QStringLiteral("/ws_enum_cfg.json");
  const QString wsDir = m_tempDir->path() + QStringLiteral("/ws_enum_open");
  QVERIFY(QDir().mkpath(wsDir));
  auto &ws = WorkspaceManager::instance();
  ws.resetForTesting();
  ws.setConfigFilePathForTesting(cfgPath);
  QVERIFY(ws.registerAndOpenWorkspaceFromUi(wsDir));

  QVERIFY(m_qmlEngine != nullptr);
  QQmlComponent wsPanelComp(m_qmlEngine.get(),
                            QUrl::fromLocalFile(QStringLiteral(
                                DESK32_SOURCE_DIR "/qml/WorkspacePanel.qml")));
  QVERIFY2(wsPanelComp.status() == QQmlComponent::Ready,
           qPrintable(wsPanelComp.errorString()));
  std::unique_ptr<QObject> wsPanel(wsPanelComp.create());
  QVERIFY(wsPanel != nullptr);

  QQmlComponent wsViewComp(
      m_qmlEngine.get(),
      QUrl::fromLocalFile(
          QStringLiteral(DESK32_SOURCE_DIR "/qml/views/WorkspaceView.qml")));
  QVERIFY2(wsViewComp.status() == QQmlComponent::Ready,
           qPrintable(wsViewComp.errorString()));
  std::unique_ptr<QObject> wsView(wsViewComp.create());
  QVERIFY(wsView != nullptr);

  // 6a. Mixed 12-file folder: 8 Imported, 1 Failed (AAC 1006), 3
  // ExcludedUnsupported (status 4), notes.txt ignored
  const QVariantList mixedWsRes = ws.importFolderFromUi(mixedDir, QString());
  QCOMPARE(mixedWsRes.size(), 12);
  int impCnt = 0, failCnt = 0, exclCnt = 0;
  for (const QVariant &item : mixedWsRes) {
    const QVariantMap m = item.toMap();
    const int st = m.value(QStringLiteral("status")).toInt();
    if (st == 0)
      ++impCnt;
    else if (st == 3)
      ++failCnt;
    else if (st == 4) {
      ++exclCnt;
      QCOMPARE(m.value(QStringLiteral("statusText")).toString(),
               QStringLiteral("Excluded"));
    }
  }
  QCOMPARE(impCnt, 8);
  QCOMPARE(failCnt, 1);
  QCOMPARE(exclCnt, 3);

  QVERIFY(QMetaObject::invokeMethod(wsPanel.get(), "handleImportFolderResults",
                                    Q_ARG(QVariant, mixedWsRes),
                                    Q_ARG(QVariant, false)));
  QCOMPARE(wsPanel->property("statusSeverity").toString(),
           QStringLiteral("error"));
  QVERIFY(wsPanel->property("statusNotice")
              .toString()
              .contains(QStringLiteral("1 failed, 3 excluded")));
  QCOMPARE(wsPanel->property("importFeedbackItems").toList().size(), 4);

  QVERIFY(QMetaObject::invokeMethod(wsView.get(), "handleImportFolderResults",
                                    Q_ARG(QVariant, mixedWsRes)));
  QCOMPARE(wsView->property("statusSeverity").toString(),
           QStringLiteral("error"));
  QVERIFY(wsView->property("statusNotice")
              .toString()
              .contains(QStringLiteral("8/9 file(s) verified, 3 excluded")));

  // 6b. Folder with playable + excluded (no failure) -> warning severity on
  // both QML surfaces
  const QString cleanWithExclDir =
      m_tempDir->path() + QStringLiteral("/ws_ok_plus_excl");
  QVERIFY(QDir().mkpath(cleanWithExclDir));
  QVERIFY(QFile::copy(baseWav, cleanWithExclDir + QStringLiteral("/ok.wav")));
  {
    QFile f(cleanWithExclDir + QStringLiteral("/excl.wma"));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("WMA");
  }
  const QVariantList warnWsRes =
      ws.importFolderFromUi(cleanWithExclDir, QString());
  QCOMPARE(warnWsRes.size(), 2);
  QVERIFY(QMetaObject::invokeMethod(wsPanel.get(), "handleImportFolderResults",
                                    Q_ARG(QVariant, warnWsRes),
                                    Q_ARG(QVariant, false)));
  QCOMPARE(wsPanel->property("statusSeverity").toString(),
           QStringLiteral("warning"));
  QVERIFY(
      wsPanel->property("statusNotice")
          .toString()
          .contains(QStringLiteral(
              "1 imported, 0 skipped, 0 conflict(s), 0 failed, 1 excluded")));
  QCOMPARE(wsPanel->property("importFeedbackItems").toList().size(), 1);

  QVERIFY(QMetaObject::invokeMethod(wsView.get(), "handleImportFolderResults",
                                    Q_ARG(QVariant, warnWsRes)));
  QCOMPARE(wsView->property("statusSeverity").toString(),
           QStringLiteral("warning"));
  QVERIFY(wsView->property("statusNotice")
              .toString()
              .contains(QStringLiteral("1/1 file(s) verified, 1 excluded")));

  // 6c. Empty / .txt-only folder in WS import -> error on both surfaces +
  // ImportFolder Warning log (7017)
  const QVariantList emptyWsRes = ws.importFolderFromUi(emptyDir, QString());
  QCOMPARE(emptyWsRes.size(), 0);
  QVERIFY(QMetaObject::invokeMethod(wsPanel.get(), "handleImportFolderResults",
                                    Q_ARG(QVariant, emptyWsRes),
                                    Q_ARG(QVariant, false)));
  QCOMPARE(wsPanel->property("statusSeverity").toString(),
           QStringLiteral("error"));
  QVERIFY(wsPanel->property("statusNotice")
              .toString()
              .contains(QStringLiteral("No playable audio files"),
                        Qt::CaseInsensitive));

  QVERIFY(QMetaObject::invokeMethod(wsView.get(), "handleImportFolderResults",
                                    Q_ARG(QVariant, emptyWsRes)));
  QCOMPARE(wsView->property("statusSeverity").toString(),
           QStringLiteral("error"));
  QVERIFY(wsView->property("statusNotice")
              .toString()
              .contains(QStringLiteral("No playable audio files"),
                        Qt::CaseInsensitive));
  QVERIFY(!wsView->property("statusNotice")
               .toString()
               .contains(QStringLiteral("0/0")));

  // 6d. Unsupported-only folder in WS import -> exclusion count visible on both
  // surfaces + logs (7016 + 7017)
  const QVariantList unsupWsRes =
      ws.importFolderFromUi(unsupOnlyDir, QString());
  QCOMPARE(unsupWsRes.size(), 2);
  QVERIFY(QMetaObject::invokeMethod(wsPanel.get(), "handleImportFolderResults",
                                    Q_ARG(QVariant, unsupWsRes),
                                    Q_ARG(QVariant, false)));
  QCOMPARE(wsPanel->property("statusSeverity").toString(),
           QStringLiteral("warning"));
  QVERIFY(wsPanel->property("statusNotice")
              .toString()
              .contains(QStringLiteral("No playable audio files"),
                        Qt::CaseInsensitive));
  QVERIFY(wsPanel->property("statusNotice")
              .toString()
              .contains(QStringLiteral("2")));

  QVERIFY(QMetaObject::invokeMethod(wsView.get(), "handleImportFolderResults",
                                    Q_ARG(QVariant, unsupWsRes)));
  QCOMPARE(wsView->property("statusSeverity").toString(),
           QStringLiteral("warning"));
  QVERIFY(wsView->property("statusNotice")
              .toString()
              .contains(QStringLiteral("No playable audio files"),
                        Qt::CaseInsensitive));
  QVERIFY(wsView->property("statusNotice")
              .toString()
              .contains(QStringLiteral("2")));

  LogService::instance().flush();
  {
    desk32::core::log::LogFilter f;
    f.category = "Workspace";
    f.limit = 200;
    const auto evs = LogService::instance().queryLogs(f);
    int exclFileLogs = 0;
    bool foundEmptyFolderLog = false;
    bool foundUnsupFolderLog = false;
    for (const auto &ev : evs) {
      if (ev.operation == "ImportFile" && ev.status == "Warning" &&
          ev.errorCode == ErrorCode::WorkspaceImportExcludedUnsupported) {
        ++exclFileLogs;
      }
      if (ev.operation == "ImportFolder" && ev.status == "Warning" &&
          ev.errorCode == ErrorCode::WorkspaceImportNoSupportedFiles) {
        const QJsonObject det =
            QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson))
                .object();
        QCOMPARE(det.value(QStringLiteral("reason")).toString(),
                 QStringLiteral("no_supported_audio_files"));
        if (ev.target == emptyDir.toStdString() &&
            det.value(QStringLiteral("excluded_unsupported_count")).toInt() ==
                0) {
          foundEmptyFolderLog = true;
        }
        if (ev.target == unsupOnlyDir.toStdString() &&
            det.value(QStringLiteral("excluded_unsupported_count")).toInt() ==
                2) {
          foundUnsupFolderLog = true;
        }
      }
    }
    QVERIFY(exclFileLogs >= 6); // 3 (mixed) + 1 (ok+excl) + 2 (unsupOnly)
    QVERIFY(foundEmptyFolderLog);
    QVERIFY(foundUnsupFolderLog);
  }

  ws.resetForTesting();
}

void TestOutputDeviceUi::testStartFromDeckAndAlbumRenderEnumerationExclusion() {
  using namespace desk32::core::log;

  auto runFfmpeg = [](const QStringList &args) -> bool {
    QProcess ff;
    ff.start(QStringLiteral("ffmpeg"), args);
    return ff.waitForFinished(15000) && ff.exitCode() == 0;
  };

  auto &ctrl = EngineController::instance();

  // 1. startFolderSessionFromDeck: mixed folder (2 wav + .aac + .dsf + .txt)
  const QString deckMixedDir =
      m_tempDir->path() + QStringLiteral("/deck_from_mixed");
  QVERIFY(QDir().mkpath(deckMixedDir));
  const QString d1 = deckMixedDir + QStringLiteral("/01_deck.wav");
  const QString d2 = deckMixedDir + QStringLiteral("/02_deck.wav");
  QVERIFY(runFfmpeg(
      {QStringLiteral("-y"), QStringLiteral("-v"), QStringLiteral("quiet"),
       QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
       QStringLiteral("sine=frequency=440:sample_rate=48000:duration=0.3"),
       QStringLiteral("-ac"), QStringLiteral("2"), QStringLiteral("-c:a"),
       QStringLiteral("pcm_s16le"), d1}));
  QVERIFY(QFile::copy(d1, d2));
  for (const QString &extra :
       {deckMixedDir + QStringLiteral("/03_excl.aac"),
        deckMixedDir + QStringLiteral("/04_excl.dsf"),
        deckMixedDir + QStringLiteral("/readme.txt")}) {
    QFile f(extra);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("EXTRA");
  }

  QVERIFY(ctrl.loadTrack(QStringLiteral("A"), d1));
  QSignalSpy noticeSpy(&ctrl, &EngineController::folderSessionNotice);
  QVERIFY(ctrl.startFolderSessionFromDeck(QStringLiteral("A")));
  QCOMPARE(ctrl.getDeckState(QStringLiteral("A"))
               .value(QStringLiteral("folderTotalTracks"))
               .toInt(),
           2);
  QCOMPARE(noticeSpy.count(), 1);
  {
    const QList<QVariant> args = noticeSpy.takeFirst();
    QCOMPARE(args.at(0).toString(), QStringLiteral("A"));
    QCOMPARE(args.at(2).toInt(), ErrorCode::FolderSessionEnumerationExcluded);
    const QString msg = args.at(3).toString();
    QVERIFY(msg.contains(QStringLiteral("2")));
    QVERIFY(msg.contains(QStringLiteral("03_excl.aac")));
    QVERIFY(msg.contains(QStringLiteral("04_excl.dsf")));
  }

  // 2. startFolderSessionFromDeck: clean folder emits NO notice and logs 0
  // excluded
  const QString deckCleanDir =
      m_tempDir->path() + QStringLiteral("/deck_from_clean");
  QVERIFY(QDir().mkpath(deckCleanDir));
  const QString c1 = deckCleanDir + QStringLiteral("/01_clean.wav");
  const QString c2 = deckCleanDir + QStringLiteral("/02_clean.wav");
  QVERIFY(QFile::copy(d1, c1));
  QVERIFY(QFile::copy(d1, c2));
  QVERIFY(ctrl.loadTrack(QStringLiteral("B"), c1));
  noticeSpy.clear();
  QVERIFY(ctrl.startFolderSessionFromDeck(QStringLiteral("B")));
  QCOMPARE(noticeSpy.count(), 0);

  LogService::instance().flush();
  {
    desk32::core::log::LogFilter f;
    f.category = "FolderSession";
    f.limit = 100;
    bool foundMixedExcl = false;
    bool foundMixedSuccess = false;
    bool foundCleanExcl = false;
    bool foundCleanSuccess = false;
    for (const auto &ev : LogService::instance().queryLogs(f)) {
      const QJsonObject det =
          QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson))
              .object();
      if (ev.operation == "EnumerationExcluded" && ev.status == "Warning" &&
          ev.errorCode == ErrorCode::FolderSessionEnumerationExcluded) {
        if (ev.target == deckMixedDir.toStdString()) {
          QCOMPARE(det.value(QStringLiteral("reason")).toString(),
                   QStringLiteral("unsupported_format"));
          QCOMPARE(det.value(QStringLiteral("excluded_count")).toInt(), 2);
          QCOMPARE(det.value(QStringLiteral("excluded_files")).toArray().size(),
                   2);
          foundMixedExcl = true;
        } else if (ev.target == deckCleanDir.toStdString()) {
          foundCleanExcl = true;
        }
      }
      if (ev.operation == "StartFromDeck" && ev.status == "Success") {
        if (ev.target == deckMixedDir.toStdString() &&
            det.value(QStringLiteral("excluded_unsupported_count")).toInt() ==
                2) {
          foundMixedSuccess = true;
        }
        if (ev.target == deckCleanDir.toStdString() &&
            det.value(QStringLiteral("excluded_unsupported_count")).toInt() ==
                0) {
          foundCleanSuccess = true;
        }
      }
    }
    QVERIFY(foundMixedExcl);
    QVERIFY(foundMixedSuccess);
    QVERIFY(!foundCleanExcl);
    QVERIFY(foundCleanSuccess);
  }

  // 3. Album Render & RenderPanel.qml visibility: mixed, unsupported-only, and
  // empty/.txt-only
  const QString cfgPath =
      m_tempDir->path() + QStringLiteral("/ws_album_enum_cfg.json");
  const QString wsDir =
      m_tempDir->path() + QStringLiteral("/ws_album_enum_open");
  QVERIFY(QDir().mkpath(wsDir));
  auto &ws = WorkspaceManager::instance();
  ws.resetForTesting();
  ws.setConfigFilePathForTesting(cfgPath);
  QVERIFY(ws.registerAndOpenWorkspaceFromUi(wsDir));

  QVERIFY(m_qmlEngine != nullptr);
  QQmlComponent renderPanelComp(
      m_qmlEngine.get(),
      QUrl::fromLocalFile(
          QStringLiteral(DESK32_SOURCE_DIR "/qml/RenderPanel.qml")));
  QVERIFY2(renderPanelComp.status() == QQmlComponent::Ready,
           qPrintable(renderPanelComp.errorString()));
  std::unique_ptr<QObject> renderPanel(renderPanelComp.create());
  QVERIFY(renderPanel != nullptr);

  // 3a. Mixed folder: 2 wav + .wma + .aac + .txt -> completes with warning
  const QString albumMixedDir =
      m_tempDir->path() + QStringLiteral("/album_mixed_dir");
  QVERIFY(QDir().mkpath(albumMixedDir));
  QVERIFY(QFile::copy(d1, albumMixedDir + QStringLiteral("/01_song.wav")));
  QVERIFY(QFile::copy(d1, albumMixedDir + QStringLiteral("/02_song.wav")));
  for (const QString &extra :
       {albumMixedDir + QStringLiteral("/03_skip.wma"),
        albumMixedDir + QStringLiteral("/04_skip.aac"),
        albumMixedDir + QStringLiteral("/notes.txt")}) {
    QFile f(extra);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("SKIP");
  }

  ctrl.resetRenderStatus();
  const QString taskId = ctrl.startAlbumRender(
      albumMixedDir, 1, 0, 48000.0, false, false, 0);
  QVERIFY(!taskId.isEmpty());
  QElapsedTimer timer;
  timer.start();
  while (!ctrl.renderEngine().isIdle() && timer.elapsed() < 20000) {
    QTest::qWait(20);
  }
  QTest::qWait(50);

  QCOMPARE(ctrl.renderStatus(), 2); // Completed
  QVERIFY(ctrl.renderErrorMessage().isEmpty());
  QVERIFY(ctrl.renderWarningMessage().contains(QStringLiteral("2")));
  QVERIFY(ctrl.renderWarningMessage().contains(QStringLiteral("03_skip.wma")));
  QVERIFY(ctrl.renderWarningMessage().contains(QStringLiteral("04_skip.aac")));
  const QVariantMap stMap = ctrl.getRenderStatus();
  const QString mixedOutDir = stMap.value(QStringLiteral("finalOutputDir")).toString();
  QVERIFY(!mixedOutDir.isEmpty());
  QCOMPARE(stMap.value(QStringLiteral("excludedUnsupportedCount")).toInt(), 2);
  QCOMPARE(
      stMap.value(QStringLiteral("excludedUnsupportedFiles")).toStringList(),
      QStringList({QStringLiteral("03_skip.wma"),
                   QStringLiteral("04_skip.aac")}));

  // 3b. Unsupported-only folder: .wma + .dff -> Failed state + Error 4007 + 4006
  const QString albumUnsupDir =
      m_tempDir->path() + QStringLiteral("/album_unsup_dir");
  QVERIFY(QDir().mkpath(albumUnsupDir));
  for (const QString &extra :
       {albumUnsupDir + QStringLiteral("/only1.wma"),
        albumUnsupDir + QStringLiteral("/only2.dff")}) {
    QFile f(extra);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("UNSUP");
  }
  const QString unsupTask = ctrl.startAlbumRender(
      albumUnsupDir, 1, 0, 48000.0, false, false, 0);
  QVERIFY(unsupTask.isEmpty());
  QCOMPARE(ctrl.renderStatus(), 3); // Failed
  QVERIFY(renderPanel->property("terminal").toBool());
  QVERIFY(ctrl.renderErrorMessage().contains(QStringLiteral("2")));
  QVERIFY(ctrl.renderErrorMessage().contains(
      QString::number(ErrorCode::RenderAlbumNoSupportedAudioFiles)));

  // 3c. Empty / .txt-only folder -> Failed state + Error 4007
  const QString albumEmptyDir =
      m_tempDir->path() + QStringLiteral("/album_empty_dir");
  QVERIFY(QDir().mkpath(albumEmptyDir));
  {
    QFile f(albumEmptyDir + QStringLiteral("/readme.txt"));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("hello");
  }
  const QString emptyTask = ctrl.startAlbumRender(
      albumEmptyDir, 1, 0, 48000.0, false, false, 0);
  QVERIFY(emptyTask.isEmpty());
  QCOMPARE(ctrl.renderStatus(), 3); // Failed
  QVERIFY(renderPanel->property("terminal").toBool());
  QVERIFY(ctrl.renderErrorMessage().contains(
      QString::number(ErrorCode::RenderAlbumNoSupportedAudioFiles)));

  // 3d. Mixed folder containing AAC .m4a + .aac/.wma/.dsf:
  // Preflight fails on AAC (1006), while QueueAlbumRender details, Warning 4006,
  // Preflight Failed details, and RESULT warning note are ALL still emitted.
  const QString albumMixedAacDir =
      m_tempDir->path() + QStringLiteral("/album_mixed_aac_dir");
  QVERIFY(QDir().mkpath(albumMixedAacDir));
  QVERIFY(QFile::copy(d1, albumMixedAacDir + QStringLiteral("/01_ok.wav")));
  QVERIFY(runFfmpeg(
      {QStringLiteral("-y"), QStringLiteral("-v"), QStringLiteral("quiet"),
       QStringLiteral("-i"), d1, QStringLiteral("-c:a"), QStringLiteral("aac"),
       albumMixedAacDir + QStringLiteral("/09_aac.m4a")}));
  for (const QString &extra :
       {albumMixedAacDir + QStringLiteral("/10_excl.aac"),
        albumMixedAacDir + QStringLiteral("/11_excl.WMA"),
        albumMixedAacDir + QStringLiteral("/12_excl.dsf")}) {
    QFile f(extra);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("EXCL");
  }

  ctrl.resetRenderStatus();
  const QString aacMixedTask = ctrl.startAlbumRender(
      albumMixedAacDir, 1, 0, 48000.0, false, false, 0);
  QVERIFY(!aacMixedTask.isEmpty());
  timer.restart();
  while (!ctrl.renderEngine().isIdle() && timer.elapsed() < 20000) {
    QTest::qWait(20);
  }
  QTest::qWait(50);

  QCOMPARE(ctrl.renderStatus(), 3); // Failed on AAC preflight
  QVERIFY(renderPanel->property("terminal").toBool());
  QVERIFY(ctrl.renderErrorMessage().contains(
      QString::number(ErrorCode::TrackAacCodecRejected)));
  QVERIFY(ctrl.renderWarningMessage().contains(QStringLiteral("3")));
  QVERIFY(ctrl.renderWarningMessage().contains(QStringLiteral("10_excl.aac")));
  QVERIFY(ctrl.renderWarningMessage().contains(QStringLiteral("11_excl.WMA")));
  QVERIFY(ctrl.renderWarningMessage().contains(QStringLiteral("12_excl.dsf")));

  LogService::instance().flush();
  {
    desk32::core::log::LogFilter f;
    f.category = "Render";
    f.limit = 150;
    bool foundMixedQueue = false;
    bool foundMixedEnumExcl = false;
    bool foundMixedInfo = false;
    bool foundMixedSuccess = false;
    bool foundUnsupEnumExcl = false;
    bool foundUnsupFail = false;
    bool foundEmptyFail = false;
    bool foundMixedAacQueue = false;
    bool foundMixedAacEnumExcl = false;
    bool foundMixedAacPreflight = false;
    for (const auto &ev : LogService::instance().queryLogs(f)) {
      const QJsonObject det =
          QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson))
              .object();
      if (ev.operation == "QueueAlbumRender" && ev.status == "Success") {
        if (ev.target == albumMixedDir.toStdString() &&
            det.value(QStringLiteral("excluded_unsupported_count")).toInt() == 2 &&
            det.value(QStringLiteral("excluded_unsupported_files")).toArray().size() == 2) {
          foundMixedQueue = true;
        }
        if (ev.target == albumMixedAacDir.toStdString() &&
            det.value(QStringLiteral("excluded_unsupported_count")).toInt() == 3 &&
            det.value(QStringLiteral("excluded_unsupported_files")).toArray().size() == 3) {
          foundMixedAacQueue = true;
        }
      }
      if (ev.operation == "AlbumEnumerationExcluded" && ev.status == "Warning" &&
          ev.errorCode == ErrorCode::RenderAlbumEnumerationExcluded) {
        QCOMPARE(det.value(QStringLiteral("reason")).toString(),
                 QStringLiteral("unsupported_format"));
        if (ev.target == albumMixedDir.toStdString()) {
          QCOMPARE(det.value(QStringLiteral("excluded_count")).toInt(), 2);
          foundMixedEnumExcl = true;
        } else if (ev.target == albumUnsupDir.toStdString()) {
          QCOMPARE(det.value(QStringLiteral("excluded_count")).toInt(), 2);
          foundUnsupEnumExcl = true;
        } else if (ev.target == albumMixedAacDir.toStdString()) {
          QCOMPARE(det.value(QStringLiteral("excluded_count")).toInt(), 3);
          QCOMPARE(det.value(QStringLiteral("excluded_files")).toArray().size(), 3);
          foundMixedAacEnumExcl = true;
        }
      }
      if (ev.operation == "Preflight" && ev.status == "Failed" &&
          ev.errorCode == ErrorCode::TrackAacCodecRejected &&
          ev.target == (albumMixedAacDir + QStringLiteral("/09_aac.m4a")).toStdString()) {
        QCOMPARE(det.value(QStringLiteral("reason")).toString(),
                 QStringLiteral("aac_codec_rejected"));
        if (det.value(QStringLiteral("excluded_unsupported_count")).toInt() == 3 &&
            det.value(QStringLiteral("excluded_unsupported_files")).toArray().size() == 3) {
          foundMixedAacPreflight = true;
        }
      }
      if (ev.operation == "AlbumRender" && ev.target == mixedOutDir.toStdString()) {
        if (ev.status == "Info" &&
            det.value(QStringLiteral("input_path")).toString() == albumMixedDir &&
            det.value(QStringLiteral("excluded_unsupported_count")).toInt() == 2 &&
            det.value(QStringLiteral("excluded_unsupported_files")).toArray().size() == 2) {
          foundMixedInfo = true;
        }
        if (ev.status == "Success" &&
            det.value(QStringLiteral("excluded_unsupported_count")).toInt() == 2 &&
            det.value(QStringLiteral("excluded_unsupported_files")).toArray().size() == 2) {
          foundMixedSuccess = true;
        }
      }
      if (ev.operation == "QueueAlbumRender" && ev.status == "Failed" &&
          ev.errorCode == ErrorCode::RenderAlbumNoSupportedAudioFiles) {
        QCOMPARE(det.value(QStringLiteral("stage")).toString(),
                 QStringLiteral("enumeration"));
        QCOMPARE(det.value(QStringLiteral("reason")).toString(),
                 QStringLiteral("no_supported_audio_files"));
        if (ev.target == albumUnsupDir.toStdString() &&
            det.value(QStringLiteral("excluded_unsupported_count")).toInt() == 2) {
          foundUnsupFail = true;
        }
        if (ev.target == albumEmptyDir.toStdString() &&
            det.value(QStringLiteral("excluded_unsupported_count")).toInt() == 0) {
          foundEmptyFail = true;
        }
      }
    }
    QVERIFY(foundMixedQueue);
    QVERIFY(foundMixedEnumExcl);
    QVERIFY(foundMixedInfo);
    QVERIFY(foundMixedSuccess);
    QVERIFY(foundUnsupEnumExcl);
    QVERIFY(foundUnsupFail);
    QVERIFY(foundEmptyFail);
    QVERIFY(foundMixedAacQueue);
    QVERIFY(foundMixedAacEnumExcl);
    QVERIFY(foundMixedAacPreflight);
  }

  ctrl.resetRenderStatus();
  ws.resetForTesting();
}

void TestOutputDeviceUi::testMainQmlCompilesWithOutputDevicePanel() {
  QVERIFY(m_qmlEngine != nullptr);
  const QUrl mainUrl =
      QUrl::fromLocalFile(QStringLiteral(DESK32_SOURCE_DIR "/qml/Main.qml"));
  QQmlComponent component(m_qmlEngine.get(), mainUrl);
  if (component.isError()) {
    qWarning() << component.errors();
  }
  QVERIFY2(component.status() == QQmlComponent::Ready,
           qPrintable(component.errorString()));
}

void TestOutputDeviceUi::testBacklightGlowLayerCompliance() {
  QVERIFY(m_qmlEngine != nullptr);

  // 1. Verify all backlight QML components & PrototypeGallery compile cleanly
  const QStringList qmlPaths = {
      QStringLiteral(DESK32_SOURCE_DIR "/qml/components/ThemeGlow.qml"),
      QStringLiteral(DESK32_SOURCE_DIR "/qml/components/BacklitGlowLayer.qml"),
      QStringLiteral(DESK32_SOURCE_DIR "/qml/components/ConsoleSwitch.qml"),
      QStringLiteral(DESK32_SOURCE_DIR "/qml/components/ConsoleToolTip.qml"),
      QStringLiteral(DESK32_SOURCE_DIR "/qml/components/ConsoleFader.qml"),
      QStringLiteral(DESK32_SOURCE_DIR "/qml/components/ConsoleKnob.qml"),
      QStringLiteral(DESK32_SOURCE_DIR "/qml/components/ConsoleButton.qml"),
      QStringLiteral(DESK32_SOURCE_DIR "/qml/PrototypeGallery.qml"),
      QStringLiteral(DESK32_SOURCE_DIR "/qml/views/ConsoleView.qml"),
  };

  for (const QString &path : qmlPaths) {
    QQmlComponent comp(m_qmlEngine.get(), QUrl::fromLocalFile(path));
    if (comp.isError()) {
      qWarning() << path << comp.errors();
    }
    QVERIFY2(comp.status() == QQmlComponent::Ready,
             qPrintable(path + ": " + comp.errorString()));
  }

  // 2. Verify zero animation/timer loops and zero heavy dynamic blur effects
  const QStringList noAnimFiles = {
      QStringLiteral(DESK32_SOURCE_DIR "/qml/components/ThemeGlow.qml"),
      QStringLiteral(DESK32_SOURCE_DIR "/qml/components/BacklitGlowLayer.qml"),
      QStringLiteral(DESK32_SOURCE_DIR "/qml/components/ConsoleSwitch.qml"),
      QStringLiteral(DESK32_SOURCE_DIR "/qml/components/ConsoleToolTip.qml"),
      QStringLiteral(DESK32_SOURCE_DIR "/qml/components/ConsoleFader.qml"),
      QStringLiteral(DESK32_SOURCE_DIR "/qml/components/ConsoleKnob.qml"),
      QStringLiteral(DESK32_SOURCE_DIR "/qml/components/ConsoleButton.qml"),
  };
  for (const QString &path : noAnimFiles) {
    QFile f(path);
    QVERIFY(f.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString src = QString::fromUtf8(f.readAll());
    QVERIFY(!src.contains(QStringLiteral("NumberAnimation")));
    QVERIFY(!src.contains(QStringLiteral("ColorAnimation")));
    QVERIFY(!src.contains(QStringLiteral("FastBlur")));
    QVERIFY(!src.contains(QStringLiteral("GaussianBlur")));
    QVERIFY(!src.contains(QStringLiteral("MultiEffect")));
    QVERIFY(!src.contains(QStringLiteral("Timer {")));
  }

  // 3. Verify ThemeGlow constants, opacity ranges, and priority resolution
  QQmlComponent themeComp(
      m_qmlEngine.get(),
      QUrl::fromLocalFile(QStringLiteral(DESK32_SOURCE_DIR "/qml/components/ThemeGlow.qml")));
  std::unique_ptr<QObject> themeObj(themeComp.create());
  QVERIFY(themeObj != nullptr);

  QCOMPARE(themeObj->property("onCoreColor").value<QColor>(), QColor("#00E5FF"));
  QCOMPARE(themeObj->property("onGlowColor").value<QColor>(), QColor("#06B6D4"));
  QCOMPARE(themeObj->property("offCoreColor").value<QColor>(), QColor("#F59E0B"));
  QCOMPARE(themeObj->property("offGlowColor").value<QColor>(), QColor("#EA580C"));
  QCOMPARE(themeObj->property("bypassCoreColor").value<QColor>(), QColor("#EF4444"));
  QCOMPARE(themeObj->property("bypassGlowColor").value<QColor>(), QColor("#DC2626"));

  const double onOp = themeObj->property("onOpacity").toDouble();
  const double offOp = themeObj->property("offOpacity").toDouble();
  const double bypOp = themeObj->property("bypassOpacity").toDouble();
  const double empOp = themeObj->property("emphasizedOpacity").toDouble();
  QVERIFY(onOp >= 0.35 && onOp <= 0.45);
  QVERIFY(offOp >= 0.25 && offOp <= 0.35);
  QVERIFY(bypOp >= 0.38 && bypOp <= 0.48);
  QVERIFY(empOp >= 0.60 && empOp <= 0.75);

  QVariant resolved;
  QMetaObject::invokeMethod(themeObj.get(), "resolveState",
                            Q_RETURN_ARG(QVariant, resolved),
                            Q_ARG(QVariant, true), Q_ARG(QVariant, true));
  QCOMPARE(resolved.toString(), QStringLiteral("bypass"));
  QMetaObject::invokeMethod(themeObj.get(), "resolveState",
                            Q_RETURN_ARG(QVariant, resolved),
                            Q_ARG(QVariant, false), Q_ARG(QVariant, true));
  QCOMPARE(resolved.toString(), QStringLiteral("on"));
  QMetaObject::invokeMethod(themeObj.get(), "resolveState",
                            Q_RETURN_ARG(QVariant, resolved),
                            Q_ARG(QVariant, false), Q_ARG(QVariant, false));
  QCOMPARE(resolved.toString(), QStringLiteral("off"));

  // 4. Verify ConsoleView bypass priority & Trim exception rule against EngineController
  auto &ctrl = EngineController::instance();
  ctrl.setDirectModeEnabled(false);
  ctrl.setGlobalDspBypass(false);

  QQmlComponent consoleComp(
      m_qmlEngine.get(),
      QUrl::fromLocalFile(QStringLiteral(DESK32_SOURCE_DIR "/qml/views/ConsoleView.qml")));
  std::unique_ptr<QObject> consoleObj(consoleComp.create());
  QVERIFY(consoleObj != nullptr);

  QCOMPARE(consoleObj->property("isChainBypassed").toBool(), false);
  QCOMPARE(consoleObj->property("isTrimBypassState").toBool(), false);

  auto *peqFreqKnob = consoleObj->findChild<QObject *>(QStringLiteral("peqFreqKnob"));
  auto *peqInTrimKnob = consoleObj->findChild<QObject *>(QStringLiteral("peqInTrimKnob"));
  auto *dspHpfKnob = consoleObj->findChild<QObject *>(QStringLiteral("dspHpfKnob"));
  auto *hpfInTrimKnob = consoleObj->findChild<QObject *>(QStringLiteral("hpfInTrimKnob"));
  auto *dspCompThreshKnob = consoleObj->findChild<QObject *>(QStringLiteral("dspCompThreshKnob"));
  auto *compInTrimKnob = consoleObj->findChild<QObject *>(QStringLiteral("compInTrimKnob"));
  auto *dspLimCeilKnob = consoleObj->findChild<QObject *>(QStringLiteral("dspLimCeilKnob"));
  auto *dspRevPreKnob = consoleObj->findChild<QObject *>(QStringLiteral("dspRevPreKnob"));
  QVERIFY(peqFreqKnob && peqInTrimKnob && dspHpfKnob && hpfInTrimKnob &&
          dspCompThreshKnob && compInTrimKnob && dspLimCeilKnob && dspRevPreKnob);

  ctrl.setGlobalDspBypass(true);
  QCOMPARE(consoleObj->property("isChainBypassed").toBool(), true);
  QCOMPARE(consoleObj->property("isGeqBypassState").toBool(), true);
  QCOMPARE(consoleObj->property("isPeqBypassState").toBool(), true);
  QCOMPARE(consoleObj->property("isTrimBypassState").toBool(), false);
  QCOMPARE(peqFreqKnob->property("glowState").toString(), QStringLiteral("bypass"));
  QCOMPARE(dspHpfKnob->property("glowState").toString(), QStringLiteral("bypass"));
  QCOMPARE(dspCompThreshKnob->property("glowState").toString(), QStringLiteral("bypass"));
  QCOMPARE(dspLimCeilKnob->property("glowState").toString(), QStringLiteral("bypass"));
  QCOMPARE(dspRevPreKnob->property("glowState").toString(), QStringLiteral("bypass"));
  QCOMPARE(peqInTrimKnob->property("glowState").toString(), QStringLiteral("on"));
  QCOMPARE(hpfInTrimKnob->property("glowState").toString(), QStringLiteral("on"));
  QCOMPARE(compInTrimKnob->property("glowState").toString(), QStringLiteral("on"));

  ctrl.setGlobalDspBypass(false);
  ctrl.setDirectModeEnabled(true);
  QCOMPARE(consoleObj->property("isChainBypassed").toBool(), true);
  QCOMPARE(consoleObj->property("isTrimBypassState").toBool(), true);
  QCOMPARE(peqFreqKnob->property("glowState").toString(), QStringLiteral("bypass"));
  QCOMPARE(dspHpfKnob->property("glowState").toString(), QStringLiteral("bypass"));
  QCOMPARE(dspCompThreshKnob->property("glowState").toString(), QStringLiteral("bypass"));
  QCOMPARE(dspLimCeilKnob->property("glowState").toString(), QStringLiteral("bypass"));
  QCOMPARE(dspRevPreKnob->property("glowState").toString(), QStringLiteral("bypass"));
  QCOMPARE(peqInTrimKnob->property("glowState").toString(), QStringLiteral("bypass"));
  QCOMPARE(hpfInTrimKnob->property("glowState").toString(), QStringLiteral("bypass"));
  QCOMPARE(compInTrimKnob->property("glowState").toString(), QStringLiteral("bypass"));

  ctrl.setDirectModeEnabled(false);
  QCOMPARE(peqInTrimKnob->property("glowState").toString(), QStringLiteral("on"));
  QCOMPARE(hpfInTrimKnob->property("glowState").toString(), QStringLiteral("on"));
  QCOMPARE(compInTrimKnob->property("glowState").toString(), QStringLiteral("on"));
  QVERIFY(dspHpfKnob->property("glowState").toString() != QStringLiteral("bypass"));

  // 4b. Verify ConsoleToolTip dark wrapping properties
  QQmlComponent tipComp(
      m_qmlEngine.get(),
      QUrl::fromLocalFile(QStringLiteral(DESK32_SOURCE_DIR "/qml/components/ConsoleToolTip.qml")));
  std::unique_ptr<QObject> tipObj(tipComp.create());
  QVERIFY(tipObj != nullptr);
  const int maxW = tipObj->property("maxToolTipWidth").toInt();
  QVERIFY(maxW >= 280 && maxW <= 360);
  tipObj->setProperty(
      "text",
      QStringLiteral("Fixed -20 dB Monitor-Only Dim (Listening & Render Monitor only; never affects Render-File)"));
  auto *tipContent = tipObj->property("contentItem").value<QObject *>();
  QVERIFY(tipContent != nullptr);
  QVERIFY(tipContent->property("implicitWidth").toDouble() <= maxW);

  // 5. Verify Render Monitor switch turns clean cyan when selected (outputRoutingMode == 1)
  auto *renderMonBtn =
      consoleObj->findChild<QObject *>(QStringLiteral("renderMonitorRouteBtn"));
  QVERIFY(renderMonBtn != nullptr);
  const int prevRoute = ctrl.outputRoutingMode();
  ctrl.setOutputRoutingMode(1);
  QCOMPARE(renderMonBtn->property("highlighted").toBool(), true);
  QCOMPARE(renderMonBtn->property("glowState").toString(), QStringLiteral("on"));
  QCOMPARE(renderMonBtn->property("accentColor").value<QColor>(), QColor("#00E5FF"));
  ctrl.setOutputRoutingMode(prevRoute);
}

void TestOutputDeviceUi::testListeningPresetModalAndComboSync() {
  auto &ctrl = EngineController::instance();
  auto &sm = desk32::core::SettingsManager::instance();
  sm.resetForTesting();
  sm.setConfigFilePathForTesting(m_tempDir->path() + "/lc_ui_settings.json");
  QVERIFY(sm.load());
  QVERIFY(ctrl.setListeningPreset(QStringLiteral("Monitor Flat")));

  QQmlComponent consoleComp(
      m_qmlEngine.get(),
      QUrl::fromLocalFile(QStringLiteral(DESK32_SOURCE_DIR "/qml/views/ConsoleView.qml")));
  QVERIFY2(consoleComp.status() == QQmlComponent::Ready,
           qPrintable(consoleComp.errorString()));
  std::unique_ptr<QObject> consoleObj(consoleComp.create());
  QVERIFY(consoleObj != nullptr);

  QQmlComponent settingsComp(
      m_qmlEngine.get(),
      QUrl::fromLocalFile(QStringLiteral(DESK32_SOURCE_DIR "/qml/views/SettingsView.qml")));
  QVERIFY2(settingsComp.status() == QQmlComponent::Ready,
           qPrintable(settingsComp.errorString()));
  std::unique_ptr<QObject> settingsObj(settingsComp.create());
  QVERIFY(settingsObj != nullptr);

  auto *routingCombo =
      consoleObj->findChild<QObject *>(QStringLiteral("routingPresetCombo"));
  auto *settingsCombo =
      settingsObj->findChild<QObject *>(QStringLiteral("settingsListeningPresetCombo"));
  QVERIFY(routingCombo != nullptr);
  QVERIFY(settingsCombo != nullptr);

  // Tweaking a Listening band transitions preset to "Custom": combo must NOT display "Monitor Flat"
  ctrl.setListeningBand(false, 4, 250.0, 3.0, 1.2, 0, true);
  QCOMPARE(ctrl.listeningPresetName(), QStringLiteral("Custom"));
  QCOMPARE(routingCombo->property("currentIndex").toInt(), -1);
  QCOMPARE(routingCombo->property("fallbackDisplayText").toString(), QStringLiteral("Custom"));
  QCOMPARE(settingsCombo->property("currentIndex").toInt(), -1);
  QCOMPARE(settingsCombo->property("fallbackDisplayText").toString(), QStringLiteral("Custom"));

  // Saving via PresetModalPopup flow updates ComboBox models live and handles overwrite/rename/delete/apply
  QQmlComponent modalComp(
      m_qmlEngine.get(),
      QUrl::fromLocalFile(QStringLiteral(DESK32_SOURCE_DIR "/qml/components/PresetModalPopup.qml")));
  QVERIFY2(modalComp.status() == QQmlComponent::Ready,
           qPrintable(modalComp.errorString()));
  std::unique_ptr<QObject> modalObj(modalComp.create());
  QVERIFY(modalObj != nullptr);
  modalObj->setProperty("activeLayer", 2);
  QMetaObject::invokeMethod(modalObj.get(), "refreshLists");

  // Factory name rejected on save with clear error
  QMetaObject::invokeMethod(modalObj.get(), "requestSave",
                            Q_ARG(QVariant, QStringLiteral("listening")),
                            Q_ARG(QVariant, QStringLiteral("Monitor Flat")));
  QCOMPARE(modalObj->property("statusIsError").toBool(), true);
  QVERIFY(modalObj->property("statusMessage").toString().contains(QStringLiteral("Monitor Flat")));

  // New user save succeeds and immediately appears in both ComboBoxes
  QMetaObject::invokeMethod(modalObj.get(), "requestSave",
                            Q_ARG(QVariant, QStringLiteral("listening")),
                            Q_ARG(QVariant, QStringLiteral("UiLcTest")));
  QCOMPARE(modalObj->property("statusIsError").toBool(), false);
  QVERIFY(routingCombo->property("model").toStringList().contains(QStringLiteral("UiLcTest")));
  QVERIFY(settingsCombo->property("model").toStringList().contains(QStringLiteral("UiLcTest")));
  QCOMPARE(routingCombo->property("currentText").toString(), QStringLiteral("UiLcTest"));
  QCOMPARE(settingsCombo->property("currentText").toString(), QStringLiteral("UiLcTest"));

  // Duplicate save triggers inline overwrite confirmation instead of bogus read-only error
  QMetaObject::invokeMethod(modalObj.get(), "requestSave",
                            Q_ARG(QVariant, QStringLiteral("listening")),
                            Q_ARG(QVariant, QStringLiteral("UiLcTest")));
  QCOMPARE(modalObj->property("pendingOverwriteKind").toString(), QStringLiteral("listening"));
  QCOMPARE(modalObj->property("pendingOverwriteName").toString(), QStringLiteral("UiLcTest"));
  ctrl.setListeningBand(false, 4, 250.0, 4.5, 1.2, 0, true);
  QMetaObject::invokeMethod(modalObj.get(), "executeSave",
                            Q_ARG(QVariant, QStringLiteral("listening")),
                            Q_ARG(QVariant, QStringLiteral("UiLcTest")),
                            Q_ARG(QVariant, true));
  QCOMPARE(modalObj->property("statusIsError").toBool(), false);

  // Switch via QML ComboBox activated(idx) handlers on both Console and Settings views
  auto *lcBadge =
      consoleObj->findChild<QObject *>(QStringLiteral("listeningOverlayBadge"));
  auto *routingLabel =
      consoleObj->findChild<QObject *>(QStringLiteral("routingPresetLabel"));
  QVERIFY(lcBadge != nullptr);
  QVERIFY(routingLabel != nullptr);
  QCOMPARE(lcBadge->property("visible").toBool(), true); // UiLcTest currently active
  QVERIFY(ctrl.setListeningPreset(QStringLiteral("Monitor Flat")));
  QCOMPARE(lcBadge->property("visible").toBool(), false); // Hidden on Monitor Flat

  const QStringList routingModel = routingCombo->property("model").toStringList();
  const qsizetype harmanIdx = routingModel.indexOf(QStringLiteral("Harman Target"));
  QVERIFY(harmanIdx >= 0);
  QVERIFY(QMetaObject::invokeMethod(routingCombo, "activated",
                                    Q_ARG(int, static_cast<int>(harmanIdx))));
  QCOMPARE(ctrl.listeningPresetName(), QStringLiteral("Harman Target"));
  QCOMPARE(ctrl.getListeningBand(false, 1).value(QStringLiteral("gainDb")).toDouble(), 4.0);
  // Active Listening Correction badge becomes visible even on 32-GEQ tab and responds to routing & bypass
  QCOMPARE(lcBadge->property("visible").toBool(), true);
  QVERIFY(lcBadge->property("text").toString().contains(QStringLiteral("Harman Target")));
  QCOMPARE(routingCombo->property("enabled").toBool(), true);

  ctrl.setGlobalDspBypass(true);
  QCOMPARE(routingCombo->property("enabled").toBool(), false);
  QVERIFY(routingLabel->property("text").toString().contains(QStringLiteral("BYP")));
  QVERIFY(lcBadge->property("text").toString().contains(QStringLiteral("BYPASSED")));
  ctrl.setGlobalDspBypass(false);
  QCOMPARE(routingCombo->property("enabled").toBool(), true);

  ctrl.setOutputRoutingMode(1); // Render Monitor disables Listening overlay badge & combo
  QCOMPARE(routingCombo->property("enabled").toBool(), false);
  QCOMPARE(lcBadge->property("visible").toBool(), false);
  ctrl.setOutputRoutingMode(0);
  QCOMPARE(routingCombo->property("enabled").toBool(), true);
  QCOMPARE(lcBadge->property("visible").toBool(), true);

  const QStringList settingsModel = settingsCombo->property("model").toStringList();
  const qsizetype clarityIdx = settingsModel.indexOf(QStringLiteral("Acoustic Clarity"));
  QVERIFY(clarityIdx >= 0);
  QVERIFY(QMetaObject::invokeMethod(settingsCombo, "activated",
                                    Q_ARG(int, static_cast<int>(clarityIdx))));
  QCOMPARE(ctrl.listeningPresetName(), QStringLiteral("Acoustic Clarity"));
  QCOMPARE(ctrl.getListeningBand(false, 5).value(QStringLiteral("gainDb")).toDouble(), -2.0);

  // Switch back to Monitor Flat then apply user preset via EngineController + check ComboBox & failure handling
  QVERIFY(ctrl.setListeningPreset(QStringLiteral("Monitor Flat")));
  QCOMPARE(ctrl.getListeningBand(false, 4).value(QStringLiteral("gainDb")).toDouble(), 0.0);
  QVERIFY(ctrl.setListeningPreset(QStringLiteral("UiLcTest")));
  QCOMPARE(ctrl.getListeningBand(false, 4).value(QStringLiteral("gainDb")).toDouble(), 4.5);
  QCOMPARE(routingCombo->property("currentText").toString(), QStringLiteral("UiLcTest"));

  // Applying a missing preset updates failure status in PresetModalPopup (not false success)
  QVERIFY(!ctrl.setListeningPreset(QStringLiteral("MissingUiLc")));
  QMetaObject::invokeMethod(modalObj.get(), "updateStatusFromReport",
                            Q_ARG(QVariant, QStringLiteral("FallbackOk")));
  QCOMPARE(modalObj->property("statusIsError").toBool(), true);
  QVERIFY(modalObj->property("statusMessage").toString().contains(QStringLiteral("MissingUiLc")));

  // Rename & delete user preset via unified EngineController endpoints updates UI lists
  QVERIFY(ctrl.renameUserDspPreset(QStringLiteral("listening"), QString(),
                                   QStringLiteral("UiLcTest"), QStringLiteral("UiLcRenamed"), false));
  QCOMPARE(ctrl.listeningPresetName(), QStringLiteral("UiLcRenamed"));
  QVERIFY(routingCombo->property("model").toStringList().contains(QStringLiteral("UiLcRenamed")));
  QVERIFY(!routingCombo->property("model").toStringList().contains(QStringLiteral("UiLcTest")));

  QVERIFY(ctrl.deleteUserDspPreset(QStringLiteral("listening"), QString(), QStringLiteral("UiLcRenamed")));
  QVERIFY(!routingCombo->property("model").toStringList().contains(QStringLiteral("UiLcRenamed")));
  QCOMPARE(ctrl.listeningPresetName(), QStringLiteral("Custom"));
  QCOMPARE(routingCombo->property("currentIndex").toInt(), -1);
  QCOMPARE(routingCombo->property("fallbackDisplayText").toString(), QStringLiteral("Custom"));

  QVERIFY(ctrl.setListeningPreset(QStringLiteral("Monitor Flat")));
  sm.resetForTesting();
}

void TestOutputDeviceUi::testDeckLockVisibilityAndOperationRejection() {
  namespace ErrorCode = desk32::core::log::ErrorCode;

  const QString lockDir = m_tempDir->path() + QStringLiteral("/deck_lock_ui_test");
  QVERIFY(QDir().mkpath(lockDir));
  const QString track1 = lockDir + QStringLiteral("/01_ref.wav");
  const QString track2 = lockDir + QStringLiteral("/02_alt.wav");
  const QString deckBTrack = lockDir + QStringLiteral("/03_deck_b.wav");
  for (const QString &p : {track1, track2, deckBTrack}) {
    QProcess ff;
    ff.start(QStringLiteral("ffmpeg"),
             {QStringLiteral("-y"), QStringLiteral("-f"),
              QStringLiteral("lavfi"), QStringLiteral("-i"),
              QStringLiteral("sine=frequency=440:sample_rate=48000:duration=1"),
              QStringLiteral("-ac"), QStringLiteral("2"), p});
    QVERIFY(ff.waitForFinished(10000) && ff.exitCode() == 0);
  }

  auto &ctrl = EngineController::instance();
  ctrl.setDeckLocked(QStringLiteral("A"), false);
  ctrl.setDeckLocked(QStringLiteral("B"), false);
  QVERIFY(ctrl.loadTrack(QStringLiteral("A"), track1));
  ctrl.play(QStringLiteral("A"));
  ctrl.pause(QStringLiteral("A"));
  ctrl.seek(QStringLiteral("A"), 2400);

  const QUrl cardUrl = QUrl::fromLocalFile(
      QStringLiteral(DESK32_SOURCE_DIR "/qml/components/DeckSlotCard.qml"));
  QQmlComponent cardComp(m_qmlEngine.get(), cardUrl);
  if (cardComp.isError())
    qWarning() << cardComp.errors();
  QVERIFY2(cardComp.status() == QQmlComponent::Ready,
           qPrintable(cardComp.errorString()));

  std::unique_ptr<QObject> cardObj(cardComp.create());
  QVERIFY2(cardObj != nullptr, qPrintable(cardComp.errorString()));
  cardObj->setProperty("deckId", QStringLiteral("A"));

  auto *lockedBadge =
      cardObj->findChild<QObject *>(QStringLiteral("deckLockedBadge"));
  auto *outerGlow =
      cardObj->findChild<QObject *>(QStringLiteral("deckLockOuterGlow"));
  auto *frameHighlight =
      cardObj->findChild<QObject *>(QStringLiteral("deckLockFrameHighlight"));
  auto *lockBtn =
      cardObj->findChild<QObject *>(QStringLiteral("deckLockButton"));
  auto *loadBtn =
      cardObj->findChild<QObject *>(QStringLiteral("deckLoadButton"));
  auto *folderBtn =
      cardObj->findChild<QObject *>(QStringLiteral("deckFolderButton"));
  QVERIFY(lockedBadge != nullptr);
  QVERIFY(outerGlow != nullptr);
  QVERIFY(frameHighlight != nullptr);
  QVERIFY(lockBtn != nullptr);
  QVERIFY(loadBtn != nullptr);
  QVERIFY(folderBtn != nullptr);

  // Unlocked initial state: badge & crimson glow hidden, lock button off
  QCOMPARE(cardObj->property("isLocked").toBool(), false);
  QCOMPARE(lockedBadge->property("visible").toBool(), false);
  QCOMPARE(outerGlow->property("visible").toBool(), false);
  QCOMPARE(frameHighlight->property("visible").toBool(), false);
  QCOMPARE(lockBtn->property("glowState").toString(), QStringLiteral("off"));
  QCOMPARE(loadBtn->property("enabled").toBool(), true);
  QCOMPARE(folderBtn->property("enabled").toBool(), true);

  // Also instantiate Main.qml to verify popup notification opens on 1046 rejection
  const QUrl mainUrl =
      QUrl::fromLocalFile(QStringLiteral(DESK32_SOURCE_DIR "/qml/Main.qml"));
  QQmlComponent mainComp(m_qmlEngine.get(), mainUrl);
  QVERIFY2(mainComp.status() == QQmlComponent::Ready,
           qPrintable(mainComp.errorString()));
  std::unique_ptr<QObject> mainObj(mainComp.create());
  QVERIFY2(mainObj != nullptr, qPrintable(mainComp.errorString()));
  mainObj->setProperty("visible", false);
  auto *noticePopup =
      mainObj->findChild<QObject *>(QStringLiteral("importErrorPopup"));
  QVERIFY(noticePopup != nullptr);
  QCOMPARE(noticePopup->property("opened").toBool(), false);

  // Engage Deck Lock on Deck A
  ctrl.setDeckLocked(QStringLiteral("A"), true);
  QCOMPARE(cardObj->property("isLocked").toBool(), true);
  QCOMPARE(lockedBadge->property("visible").toBool(), true);
  QCOMPARE(outerGlow->property("visible").toBool(), true);
  QCOMPARE(frameHighlight->property("visible").toBool(), true);
  QCOMPARE(lockBtn->property("glowState").toString(), QStringLiteral("bypass"));
  QCOMPARE(loadBtn->property("enabled").toBool(), true);
  QCOMPARE(folderBtn->property("enabled").toBool(), true);

  // 1. Clicking Load on locked Deck A triggers 1046 rejection + popup + log
  QSignalSpy failSpy(&ctrl, &EngineController::deckLoadFailed);
  QVERIFY(QMetaObject::invokeMethod(loadBtn, "clicked"));
  QCOMPARE(failSpy.count(), 1);
  {
    const QList<QVariant> args = failSpy.takeFirst();
    QCOMPARE(args.at(0).toString(), QStringLiteral("A"));
    QCOMPARE(args.at(2).toInt(), ErrorCode::DeckLockedOperationRejected);
    QVERIFY(args.at(3).toString().contains(QStringLiteral("Deck A")));
    QVERIFY(args.at(3).toString().contains(QStringLiteral("locked"),
                                           Qt::CaseInsensitive));
  }
  QCOMPARE(ctrl.lastTrackLoadErrorCode(),
           ErrorCode::DeckLockedOperationRejected);
  QCOMPARE(noticePopup->property("opened").toBool(), true);
  QVERIFY(noticePopup->property("msg").toString().contains(
      QStringLiteral("Deck A")));
  QMetaObject::invokeMethod(noticePopup, "close");
  QCOMPARE(noticePopup->property("opened").toBool(), false);

  // Direct loadTrack while locked also rejects with 1046 and opens popup
  QVERIFY(!ctrl.loadTrack(QStringLiteral("A"), track2));
  QCOMPARE(ctrl.lastTrackLoadErrorCode(),
           ErrorCode::DeckLockedOperationRejected);
  QCOMPARE(noticePopup->property("opened").toBool(), true);
  QMetaObject::invokeMethod(noticePopup, "close");

  // 2. Clicking Folder on locked Deck A triggers 1046 rejection + popup + log
  failSpy.clear();
  QVERIFY(QMetaObject::invokeMethod(folderBtn, "clicked"));
  QCOMPARE(failSpy.count(), 1);
  {
    const QList<QVariant> args = failSpy.takeFirst();
    QCOMPARE(args.at(0).toString(), QStringLiteral("A"));
    QCOMPARE(args.at(2).toInt(), ErrorCode::DeckLockedOperationRejected);
    QVERIFY(args.at(3).toString().contains(QStringLiteral("Deck A")));
    QVERIFY(args.at(3).toString().contains(QStringLiteral("folder session"),
                                           Qt::CaseInsensitive));
  }
  QCOMPARE(noticePopup->property("opened").toBool(), true);
  QMetaObject::invokeMethod(noticePopup, "close");

  // Direct startFolderSession & startFolderSessionFromDeck while locked reject with 1046
  QVERIFY(!ctrl.startFolderSession(QStringLiteral("A"), lockDir));
  QCOMPARE(ctrl.lastTrackLoadErrorCode(),
           ErrorCode::DeckLockedOperationRejected);
  QMetaObject::invokeMethod(noticePopup, "close");
  QVERIFY(!ctrl.startFolderSessionFromDeck(QStringLiteral("A")));
  QCOMPARE(ctrl.lastTrackLoadErrorCode(),
           ErrorCode::DeckLockedOperationRejected);
  QMetaObject::invokeMethod(noticePopup, "close");

  // 3. Verify Log entries (status=Failed, code=1046, details contain deck & attempted_operation)
  LogService::instance().flush();
  {
    desk32::core::log::LogFilter fDeck;
    fDeck.category = "Deck";
    fDeck.limit = 100;
    bool foundLoadReject = false;
    for (const auto &ev : LogService::instance().queryLogs(fDeck)) {
      if (ev.operation == "LoadTrack" && ev.status == "Failed" &&
          ev.errorCode == ErrorCode::DeckLockedOperationRejected) {
        const QJsonObject det =
            QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson))
                .object();
        if (det.value(QStringLiteral("deck")).toString() == QStringLiteral("A") &&
            det.value(QStringLiteral("attempted_operation")).toString() ==
                QStringLiteral("LoadTrack") &&
            det.value(QStringLiteral("deck_locked")).toBool()) {
          foundLoadReject = true;
          break;
        }
      }
    }
    QVERIFY(foundLoadReject);

    desk32::core::log::LogFilter fFolder;
    fFolder.category = "FolderSession";
    fFolder.limit = 100;
    bool foundFolderReject = false;
    bool foundFolderFromDeckReject = false;
    for (const auto &ev : LogService::instance().queryLogs(fFolder)) {
      if (ev.status == "Failed" &&
          ev.errorCode == ErrorCode::DeckLockedOperationRejected) {
        const QJsonObject det =
            QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson))
                .object();
        if (det.value(QStringLiteral("deck")).toString() == QStringLiteral("A") &&
            det.value(QStringLiteral("deck_locked")).toBool()) {
          const QString att =
              det.value(QStringLiteral("attempted_operation")).toString();
          if (att == QStringLiteral("StartFolderSession"))
            foundFolderReject = true;
          if (att == QStringLiteral("StartFolderSessionFromDeck"))
            foundFolderFromDeckReject = true;
        }
      }
    }
    QVERIFY(foundFolderReject);
    QVERIFY(foundFolderFromDeckReject);
  }

  // 4. Deck A state (track, playhead, state) untouched; transport & Deck B still work
  const QVariantMap stLocked = ctrl.getDeckState(QStringLiteral("A"));
  QCOMPARE(stLocked.value(QStringLiteral("path")).toString(), track1);
  QCOMPARE(stLocked.value(QStringLiteral("playhead")).toLongLong(), 2400ll);
  QCOMPARE(stLocked.value(QStringLiteral("state")).toInt(), 2); // Paused
  QCOMPARE(stLocked.value(QStringLiteral("folderActive")).toBool(), false);

  ctrl.play(QStringLiteral("A"));
  QCOMPARE(ctrl.getDeckState(QStringLiteral("A"))
               .value(QStringLiteral("state"))
               .toInt(),
           1);
  ctrl.seek(QStringLiteral("A"), 1200);
  QCOMPARE(ctrl.getDeckState(QStringLiteral("A"))
               .value(QStringLiteral("playhead"))
               .toLongLong(),
           1200ll);
  ctrl.stop(QStringLiteral("A"));
  QVERIFY(ctrl.loadTrack(QStringLiteral("B"), deckBTrack));

  // 5. Unlock Deck A: badge & crimson glow disappear and loading works again
  ctrl.setDeckLocked(QStringLiteral("A"), false);
  QCOMPARE(cardObj->property("isLocked").toBool(), false);
  QCOMPARE(lockedBadge->property("visible").toBool(), false);
  QCOMPARE(outerGlow->property("visible").toBool(), false);
  QCOMPARE(frameHighlight->property("visible").toBool(), false);
  QCOMPARE(lockBtn->property("glowState").toString(), QStringLiteral("off"));
  QVERIFY(ctrl.loadTrack(QStringLiteral("A"), track2));
  QCOMPARE(ctrl.getDeckState(QStringLiteral("A"))
               .value(QStringLiteral("path"))
               .toString(),
           track2);
  ctrl.stop(QStringLiteral("A"));
}

void TestOutputDeviceUi::testFolderSessionEndUiAndDeckBorderColors() {
  const QString fsDir = m_tempDir->path() + QStringLiteral("/folder_end_ui");
  QDir().mkpath(fsDir);
  const QString track1 = fsDir + QStringLiteral("/01_first.wav");
  const QString track2 = fsDir + QStringLiteral("/02_second.wav");
  const QString standalone = m_tempDir->path() + QStringLiteral("/standalone.wav");
  for (const QString &p : {track1, track2, standalone}) {
    QProcess ff;
    ff.start(QStringLiteral("ffmpeg"),
             {QStringLiteral("-y"), QStringLiteral("-f"),
              QStringLiteral("lavfi"), QStringLiteral("-i"),
              QStringLiteral("sine=frequency=440:sample_rate=48000:duration=1"),
              QStringLiteral("-ac"), QStringLiteral("2"), p});
    QVERIFY(ff.waitForFinished(10000) && ff.exitCode() == 0);
  }

  auto &ctrl = EngineController::instance();
  ctrl.setDeckLocked(QStringLiteral("A"), false);
  ctrl.setDeckLocked(QStringLiteral("B"), false);
  ctrl.setSwitchingMode(0);
  ctrl.switchDeck(QStringLiteral("A"), 0);
  QVERIFY(ctrl.loadTrack(QStringLiteral("A"), standalone));
  QVERIFY(ctrl.loadTrack(QStringLiteral("B"), standalone));

  const QUrl cardUrl = QUrl::fromLocalFile(
      QStringLiteral(DESK32_SOURCE_DIR "/qml/components/DeckSlotCard.qml"));
  QQmlComponent cardComp(m_qmlEngine.get(), cardUrl);
  QVERIFY2(cardComp.status() == QQmlComponent::Ready,
           qPrintable(cardComp.errorString()));

  std::unique_ptr<QObject> cardA(cardComp.create());
  std::unique_ptr<QObject> cardB(cardComp.create());
  QVERIFY(cardA != nullptr && cardB != nullptr);
  cardA->setProperty("deckId", QStringLiteral("A"));
  cardB->setProperty("deckId", QStringLiteral("B"));

  auto *pillA = cardA->findChild<QObject *>(QStringLiteral("folderSessionPill"));
  auto *pillLblA =
      cardA->findChild<QObject *>(QStringLiteral("folderSessionPillLabel"));
  auto *oledBannerA =
      cardA->findChild<QObject *>(QStringLiteral("oledFolderBanner"));
  auto *oledBannerLblA =
      cardA->findChild<QObject *>(QStringLiteral("oledFolderBannerLabel"));
  auto *oledBannerFolderLblA = cardA->findChild<QObject *>(
      QStringLiteral("oledFolderBannerFolderNameLabel"));
  auto *stepLblA =
      cardA->findChild<QObject *>(QStringLiteral("folderStepCounterLabel"));
  auto *stopBtnA = cardA->findChild<QObject *>(QStringLiteral("deckStopButton"));
  auto *playBtnB = cardB->findChild<QObject *>(QStringLiteral("deckPlayButton"));
  auto *flashHoldA =
      cardA->findChild<QObject *>(QStringLiteral("folderSessionEndFlashHold"));
  auto *flashFadeA =
      cardA->findChild<QObject *>(QStringLiteral("folderSessionEndFlashFade"));
  QVERIFY(pillA && pillLblA && oledBannerA && oledBannerLblA &&
          oledBannerFolderLblA && stepLblA && stopBtnA && playBtnB &&
          flashHoldA && flashFadeA);
  QCOMPARE(flashHoldA->property("duration").toInt(), 6000);
  QCOMPARE(flashFadeA->property("duration").toInt(), 2000);

  const QUrl consoleUrl = QUrl::fromLocalFile(
      QStringLiteral(DESK32_SOURCE_DIR "/qml/views/ConsoleView.qml"));
  QQmlComponent consoleComp(m_qmlEngine.get(), consoleUrl);
  QVERIFY2(consoleComp.status() == QQmlComponent::Ready,
           qPrintable(consoleComp.errorString()));
  std::unique_ptr<QObject> consoleObj(consoleComp.create());
  QVERIFY(consoleObj != nullptr);
  auto *quickAbBtn =
      consoleObj->findChild<QObject *>(QStringLiteral("quickSwitchABButton"));
  QVERIFY(quickAbBtn != nullptr);

  // §6 Normal active deck uses cyan border
  QCOMPARE(cardA->property("folderActive").toBool(), false);
  QCOMPARE(cardA->property("borderColor").value<QColor>(), QColor("#2CD6F2"));
  QCOMPARE(stopBtnA->property("toolTipText").toString(),
           QStringLiteral("Stop Deck A"));
  QCOMPARE(playBtnB->property("toolTipText").toString(),
           QStringLiteral("Play Deck B"));
  QCOMPARE(quickAbBtn->property("toolTipText").toString(),
           QStringLiteral("Quick Switch Active Deck between A and B"));

  // Start Folder Session on Deck A: standby amber (#C88D22), violet while playing (#A78BFA), #C88D22 when paused
  QVERIFY(ctrl.startFolderSession(QStringLiteral("A"), fsDir, {}));
  QCOMPARE(cardA->property("folderActive").toBool(), true);
  QCOMPARE(cardA->property("borderColor").value<QColor>(), QColor("#C88D22"));
  QCOMPARE(pillA->property("visible").toBool(), true);
  QCOMPARE(oledBannerA->property("visible").toBool(), true);
  QCOMPARE(pillA->property("height").toDouble(), 18.0);
  QCOMPARE(oledBannerA->property("height").toDouble(), 18.0);
  QCOMPARE(pillA->property("color").value<QColor>(), QColor("#241908"));
  QCOMPARE(oledBannerFolderLblA->property("color").value<QColor>(),
           QColor("#F0D699"));
  QCOMPARE(stopBtnA->property("toolTipText").toString(),
           QStringLiteral("Stop Deck A (also ends Folder Session)"));

  ctrl.play(QStringLiteral("A"));
  QCOMPARE(cardA->property("isPlaying").toBool(), true);
  QCOMPARE(cardA->property("borderColor").value<QColor>(), QColor("#D8B4FE"));
  QCOMPARE(cardA->property("accentColor").value<QColor>(), QColor("#99D8B4FE"));
  QCOMPARE(pillA->property("color").value<QColor>(), QColor("#211A33"));
  QCOMPARE(pillA->property("border").value<QObject *>()->property("color").value<QColor>(),
           QColor("#D8B4FE"));
  QCOMPARE(pillLblA->property("color").value<QColor>(), QColor("#F5F3FF"));
  QCOMPARE(oledBannerA->property("color").value<QColor>(), QColor("#211A33"));
  QCOMPARE(oledBannerA->property("border").value<QObject *>()->property("color").value<QColor>(),
           QColor("#D8B4FE"));
  QCOMPARE(oledBannerLblA->property("color").value<QColor>(),
           QColor("#F5F3FF"));
  QCOMPARE(oledBannerFolderLblA->property("color").value<QColor>(),
           QColor("#EDE9FE"));

  ctrl.pause(QStringLiteral("A"));
  QCOMPARE(cardA->property("isPaused").toBool(), true);
  QCOMPARE(cardA->property("borderColor").value<QColor>(), QColor("#C88D22"));
  QCOMPARE(cardA->property("accentColor").value<QColor>(), QColor("#30F5B841"));
  QCOMPARE(pillA->property("color").value<QColor>(), QColor("#241908"));
  QCOMPARE(oledBannerFolderLblA->property("color").value<QColor>(),
           QColor("#F0D699"));

  // §5 Comparative tooltips change only when switchingMode === 1 and involved deck is folderActive
  QCOMPARE(playBtnB->property("toolTipText").toString(),
           QStringLiteral("Play Deck B"));
  QCOMPARE(quickAbBtn->property("toolTipText").toString(),
           QStringLiteral("Quick Switch Active Deck between A and B"));
  ctrl.setSwitchingMode(1);
  QVERIFY(playBtnB->property("toolTipText").toString().contains(
      QStringLiteral("Folder Session")));
  QVERIFY(quickAbBtn->property("toolTipText").toString().contains(
      QStringLiteral("Folder Session")));
  ctrl.setSwitchingMode(0);
  QCOMPARE(playBtnB->property("toolTipText").toString(),
           QStringLiteral("Play Deck B"));

  // §1 + §2 user_stop: ENDED (STOP) · 1/2, RED, RED flash, center stepper stays "="
  ctrl.stop(QStringLiteral("A"));
  QCOMPARE(cardA->property("folderActive").toBool(), false);
  QCOMPARE(cardA->property("endedSessionActive").toBool(), true);
  QCOMPARE(pillA->property("visible").toBool(), true);
  QCOMPARE(oledBannerA->property("visible").toBool(), true);
  QCOMPARE(pillLblA->property("text").toString(), QStringLiteral("ENDED"));
  QCOMPARE(oledBannerLblA->property("text").toString(),
           QStringLiteral("ENDED (STOP) · 1/2"));
  QCOMPARE(pillA->property("color").value<QColor>(), QColor("#2B1216"));
  QCOMPARE(oledBannerA->property("border").value<QObject *>()->property("color").value<QColor>(),
           QColor("#EF4444"));
  QCOMPARE(oledBannerLblA->property("color").value<QColor>(),
           QColor("#FECACA"));
  QCOMPARE(stepLblA->property("text").toString(), QStringLiteral("="));
  QCOMPARE(cardA->property("sessionEndFlashColor").value<QColor>(),
           QColor("#FF5252"));
  QVERIFY(cardA->property("sessionEndFlashOpacity").toDouble() > 0.0);

  // Starting a new folder session immediately clears ended state
  QVERIFY(ctrl.startFolderSession(QStringLiteral("A"), fsDir, {}));
  QCOMPARE(cardA->property("folderActive").toBool(), true);
  QCOMPARE(cardA->property("endedSessionActive").toBool(), false);
  QCOMPARE(oledBannerLblA->property("text").toString(),
           QStringLiteral("FOLDER 1/2"));

  // §1 + §2 comparative_switch: CANCELLED (COMPARE) · 1/2, RED, RED flash with ~2.0s duration (800ms hold + 1200ms fade)
  ctrl.setSwitchingMode(1);
  ctrl.quickSwitchAB();
  QCOMPARE(cardA->property("endedSessionActive").toBool(), true);
  QCOMPARE(pillLblA->property("text").toString(), QStringLiteral("CANCELLED"));
  QCOMPARE(oledBannerLblA->property("text").toString(),
           QStringLiteral("CANCELLED (COMPARE) · 1/2"));
  QCOMPARE(oledBannerA->property("border").value<QObject *>()->property("color").value<QColor>(),
           QColor("#EF4444"));
  QCOMPARE(cardA->property("sessionEndFlashColor").value<QColor>(),
           QColor("#FF5252"));
  QVERIFY(cardA->property("sessionEndFlashOpacity").toDouble() > 0.0);
  QTest::qWait(500);
  QCOMPARE(cardA->property("sessionEndFlashOpacity").toDouble(), 1.0);

  // §1 + §2 + §6 deck_locked: red border wins, DISCARDED (DECK LOCKED) · 1/2, red flash
  ctrl.setSwitchingMode(0);
  ctrl.switchDeck(QStringLiteral("A"), 0);
  QVERIFY(ctrl.startFolderSession(QStringLiteral("A"), fsDir, {}));
  ctrl.setDeckLocked(QStringLiteral("A"), true);
  QCOMPARE(cardA->property("borderColor").value<QColor>(), QColor("#EF4444"));
  QCOMPARE(pillLblA->property("text").toString(), QStringLiteral("DISCARDED"));
  QCOMPARE(oledBannerLblA->property("text").toString(),
           QStringLiteral("DISCARDED (DECK LOCKED) · 1/2"));
  QCOMPARE(cardA->property("sessionEndFlashColor").value<QColor>(),
           QColor("#FF5252"));
  QVERIFY(cardA->property("sessionEndFlashOpacity").toDouble() > 0.0);
  ctrl.setDeckLocked(QStringLiteral("A"), false);

  // §1 + §2 track_replaced: DISCARDED (TRACK REPLACED) · 1/2, red flash
  QVERIFY(ctrl.startFolderSession(QStringLiteral("A"), fsDir, {}));
  QVERIFY(ctrl.loadTrack(QStringLiteral("A"), standalone));
  QCOMPARE(pillLblA->property("text").toString(), QStringLiteral("DISCARDED"));
  QCOMPARE(oledBannerLblA->property("text").toString(),
           QStringLiteral("DISCARDED (TRACK REPLACED) · 1/2"));
  QCOMPARE(cardA->property("sessionEndFlashColor").value<QColor>(),
           QColor("#FF5252"));

  // §1 + §2 end_of_folder: COMPLETE (END OF FOLDER) · 2/2, emerald green, 8.0s green flash
  QVERIFY(ctrl.startFolderSession(QStringLiteral("A"), fsDir, {}));
  ctrl.advanceFolderNext(QStringLiteral("A"));
  QCOMPARE(cardA->property("sessionEndFlashOpacity").toDouble(), 0.0);
  ctrl.advanceFolderNext(QStringLiteral("A"));
  QCOMPARE(cardA->property("folderActive").toBool(), false);
  QCOMPARE(pillLblA->property("text").toString(), QStringLiteral("COMPLETE"));
  QCOMPARE(oledBannerLblA->property("text").toString(),
           QStringLiteral("COMPLETE (END OF FOLDER) · 2/2"));
  QCOMPARE(pillA->property("color").value<QColor>(), QColor("#092418"));
  QCOMPARE(oledBannerA->property("border").value<QObject *>()->property("color").value<QColor>(),
           QColor("#00E676"));
  QCOMPARE(oledBannerLblA->property("color").value<QColor>(),
           QColor("#86EFAC"));
  QCOMPARE(cardA->property("sessionEndFlashColor").value<QColor>(),
           QColor("#00E676"));
  QVERIFY(cardA->property("sessionEndFlashOpacity").toDouble() > 0.0);

  // §1 track_closed and error reasons via signal
  emit ctrl.folderSessionEnded(QStringLiteral("A"),
                               QStringLiteral("track_closed"), fsDir, 0, 2);
  QCOMPARE(pillLblA->property("text").toString(), QStringLiteral("DISCARDED"));
  QCOMPARE(oledBannerLblA->property("text").toString(),
           QStringLiteral("DISCARDED (TRACK CLOSED) · 1/2"));

  for (const QString &errReason :
       {QStringLiteral("decode_error"), QStringLiteral("open_initial_failed"),
        QStringLiteral("open_track_failed"), QStringLiteral("read_ahead_failed")}) {
    emit ctrl.folderSessionEnded(QStringLiteral("A"), errReason, fsDir, 1, 2);
    QCOMPARE(pillLblA->property("text").toString(), QStringLiteral("ABORTED"));
    QCOMPARE(oledBannerLblA->property("text").toString(),
             QStringLiteral("ABORTED (ERROR) · 2/2"));
    QCOMPARE(cardA->property("sessionEndFlashColor").value<QColor>(),
             QColor("#FF5252"));
  }

  // Clear via clearEndedSessionState() (timer callback behavior)
  QVERIFY(QMetaObject::invokeMethod(cardA.get(), "clearEndedSessionState"));
  QCOMPARE(cardA->property("endedSessionActive").toBool(), false);
  QCOMPARE(pillA->property("visible").toBool(), false);
  QCOMPARE(oledBannerA->property("visible").toBool(), false);
}

void TestOutputDeviceUi::testLogViewFilteredExportIgnoresDisplayLimit() {
  auto &logSvc = LogService::instance();
  const qint64 baselineSessionCount = logSvc.filteredEventCount(
      QVariantMap{{QStringLiteral("category"), QStringLiteral("Session")}});
  const int addedSessionCount = 560;
  for (int i = 0; i < addedSessionCount; ++i) {
    logSvc.log(QStringLiteral("Session"), QStringLiteral("SessionTick"),
               QStringLiteral("Info"),
               QStringLiteral("Session event %1").arg(i),
               QStringLiteral("System"), QStringLiteral("App"),
               QStringLiteral("{}"));
  }
  for (int i = 0; i < 25; ++i) {
    logSvc.log(QStringLiteral("Deck"), QStringLiteral("LoadTrack"),
               QStringLiteral("Success"),
               QStringLiteral("Deck event %1").arg(i),
               QStringLiteral("Deck"), QStringLiteral("A"),
               QStringLiteral("{}"));
  }
  logSvc.flush();

  const qint64 expectedSessionTotal = baselineSessionCount + addedSessionCount;
  QCOMPARE(logSvc.filteredEventCount(QVariantMap{
               {QStringLiteral("category"), QStringLiteral("Session")}}),
           expectedSessionTotal);

  const QUrl logViewUrl = QUrl::fromLocalFile(
      QStringLiteral(DESK32_SOURCE_DIR "/qml/views/LogView.qml"));
  QQmlComponent logComp(m_qmlEngine.get(), logViewUrl);
  QVERIFY2(logComp.status() == QQmlComponent::Ready,
           qPrintable(logComp.errorString()));
  std::unique_ptr<QObject> logObj(logComp.create());
  QVERIFY(logObj != nullptr);

  logObj->setProperty("categoryFilter", QStringLiteral("Session"));

  auto checkLimitAndExport = [&](int limitVal, const QString &outFile) {
    logObj->setProperty("limitCount", limitVal);
    QVERIFY(QMetaObject::invokeMethod(logObj.get(), "refresh"));

    const QVariantList displayed =
        logObj->property("rawLogs").toList();
    QCOMPARE(displayed.size(),
             static_cast<int>(std::min<qint64>(expectedSessionTotal, limitVal)));
    QCOMPARE(logObj->property("totalFilteredCount").toLongLong(),
             expectedSessionTotal);

    QVariant summaryVar;
    QVERIFY(QMetaObject::invokeMethod(logObj.get(), "activeFilterSummary",
                                      Q_RETURN_ARG(QVariant, summaryVar)));
    QVERIFY(!summaryVar.toString().contains(QStringLiteral("Limit:")));

    QVariant okVar;
    QVERIFY(QMetaObject::invokeMethod(
        logObj.get(), "performJsonlExport", Q_RETURN_ARG(QVariant, okVar),
        Q_ARG(QVariant, outFile),
        Q_ARG(QVariant, QStringLiteral("displayed"))));
    QCOMPARE(okVar.toBool(), true);
    QVERIFY(logObj->property("exportFeedbackText")
                .toString()
                .contains(QString::number(expectedSessionTotal)));

    QFile f(outFile);
    QVERIFY(f.open(QIODevice::ReadOnly | QIODevice::Text));
    QList<QByteArray> lines = f.readAll().split('\n');
    lines.removeAll(QByteArray());
    QCOMPARE(lines.size(), static_cast<int>(expectedSessionTotal));
    for (const QByteArray &line : lines) {
      const QJsonObject obj = QJsonDocument::fromJson(line).object();
      QCOMPARE(obj["category"].toString(), QStringLiteral("Session"));
      QVERIFY(!obj["timestamp_local"].toString().isEmpty());
      QVERIFY(!obj["timestamp_utc"].toString().isEmpty());
      QVERIFY(!obj["local_utc_offset"].toString().isEmpty());
    }
  };

  // Default 500, lower 200, higher 1000: display table respects limitCount, filtered export outputs ALL matching rows
  checkLimitAndExport(500, m_tempDir->path() + "/logview_export_500.jsonl");
  checkLimitAndExport(200, m_tempDir->path() + "/logview_export_200.jsonl");
  checkLimitAndExport(1000, m_tempDir->path() + "/logview_export_1000.jsonl");
}

void TestOutputDeviceUi::testQtQmlConsoleSuppressionAndLogRouting() {
  if (qEnvironmentVariableIsSet("DESK32_DEBUG_LOG")) {
    QSKIP("DESK32_DEBUG_LOG is set in environment");
  }
  QVERIFY(m_qmlEngine != nullptr);

  int pipeFds[2]{-1, -1};
  QCOMPARE(::pipe(pipeFds), 0);
  const int savedStderr = ::dup(STDERR_FILENO);
  QVERIFY(savedStderr >= 0);
  ::fflush(stderr);
  QVERIFY(::dup2(pipeFds[1], STDERR_FILENO) >= 0);
  ::close(pipeFds[1]);

  QtMessageHandler prevHandler =
      qInstallMessageHandler(&desk32::core::log::detail::desk32QtMessageHandler);

  {
    qDebug("suppressed debug chatter %d", 1);
    qInfo("suppressed info chatter %d", 2);
    qWarning("captured qt warning marker 7711");

    QQmlComponent comp(m_qmlEngine.get());
    comp.setData(
        "import QtQuick 2.15\n"
        "QtObject {\n"
        "  Component.onCompleted: {\n"
        "    console.log('suppressed qml log');\n"
        "    console.warn('captured qml warning marker 7722');\n"
        "    console.error('captured qml error marker 7733');\n"
        "  }\n"
        "}\n",
        QUrl(QStringLiteral("qrc:/test_console_suppression.qml")));
    QVERIFY2(comp.isReady(), qPrintable(comp.errorString()));
    std::unique_ptr<QObject> obj(comp.create());
    QVERIFY(obj != nullptr);

    // Also verify PipeWire stream error callback (installed by initTestCase's EngineController::initialize)
    // produces zero stderr and routes to LogService without re-spawning worker threads.
    auto tmpPw = std::make_unique<desk32::engine::backend::PipeWireAudioOutput>();
    desk32::engine::backend::PipeWireAudioOutput::onStreamStateChanged(
        tmpPw.get(), 1 /*Connecting*/, -1 /*PW_STREAM_STATE_ERROR*/,
        "simulated pw stream error 7744");
  }

  qInstallMessageHandler(prevHandler);
  ::fflush(stderr);
  ::dup2(savedStderr, STDERR_FILENO);
  ::close(savedStderr);

  QByteArray leakedStderr;
  char buf[1024];
  while (true) {
    const ssize_t n = ::read(pipeFds[0], buf, sizeof(buf));
    if (n <= 0)
      break;
    leakedStderr.append(buf, static_cast<int>(n));
  }
  ::close(pipeFds[0]);

  QVERIFY2(leakedStderr.isEmpty(),
           qPrintable(QString("Expected zero stderr output under Desk32 Qt/PipeWire suppression, got %1 bytes: %2")
                          .arg(leakedStderr.size())
                          .arg(QString::fromUtf8(leakedStderr))));

  LogService::instance().flush();
  bool foundQtWarn = false;
  bool foundQmlWarn = false;
  bool foundQmlErr = false;
  bool foundSuppressedDebug = false;
  bool foundPwStreamErr = false;
  for (const auto &ev : LogService::instance().queryLogs()) {
    if (ev.message.find("suppressed debug chatter") != std::string::npos ||
        ev.message.find("suppressed info chatter") != std::string::npos ||
        ev.message.find("suppressed qml log") != std::string::npos) {
      foundSuppressedDebug = true;
    }
    if (ev.errorCode == desk32::core::log::ErrorCode::QtRuntimeDiagnostic) {
      if (ev.message.find("captured qt warning marker 7711") != std::string::npos)
        foundQtWarn = true;
      if (ev.message.find("captured qml warning marker 7722") != std::string::npos)
        foundQmlWarn = true;
      if (ev.message.find("captured qml error marker 7733") != std::string::npos)
        foundQmlErr = true;
    }
    if (ev.errorCode == desk32::core::log::ErrorCode::PipeWireStreamError &&
        ev.message.find("simulated pw stream error 7744") != std::string::npos) {
      foundPwStreamErr = true;
    }
  }
  QVERIFY(!foundSuppressedDebug);
  QVERIFY(foundQtWarn);
  QVERIFY(foundQmlWarn);
  QVERIFY(foundQmlErr);
  QVERIFY(foundPwStreamErr);
}

void TestOutputDeviceUi::testLogViewCurrentSessionFilter() {
  auto &logSvc = LogService::instance();
  const QString priorSessionTag = QStringLiteral("sess-prior-99999999");

  auto priorEv = desk32::core::log::LogEvent::create(
      desk32::core::log::LogLevel::Info, "Session", "Prior session event",
      ("{\"v\":1,\"session_id\":\"" + priorSessionTag.toStdString() + "\"}"),
      "SessionStart", "System", "App");
  logSvc.postLog(priorEv);

  logSvc.log(QStringLiteral("Deck"), QStringLiteral("LoadTrack"),
             QStringLiteral("Success"),
             QStringLiteral("Current session deck log"),
             QStringLiteral("Deck"), QStringLiteral("A"),
             QStringLiteral("{}"));
  auto rtEv = desk32::core::log::LogEvent::create(
      desk32::core::log::LogLevel::Warning, "AudioBackend",
      "Current session realtime log", "{}", "PipeWireStream", "Device",
      "PipeWire", 1002);
  logSvc.postRealtimeLog(rtEv);
  logSvc.flush();

  const QUrl logViewUrl = QUrl::fromLocalFile(
      QStringLiteral(DESK32_SOURCE_DIR "/qml/views/LogView.qml"));
  QQmlComponent logComp(m_qmlEngine.get(), logViewUrl);
  QVERIFY2(logComp.status() == QQmlComponent::Ready,
           qPrintable(logComp.errorString()));
  std::unique_ptr<QObject> logObj(logComp.create());
  QVERIFY(logObj != nullptr);

  // Default is off: prior-session event is visible
  QCOMPARE(logObj->property("currentSessionOnly").toBool(), false);
  bool sawPriorBeforeFilter = false;
  for (const QVariant &v : logObj->property("rawLogs").toList()) {
    if (v.toMap().value("message").toString() ==
        QStringLiteral("Prior session event")) {
      sawPriorBeforeFilter = true;
      break;
    }
  }
  QVERIFY(sawPriorBeforeFilter);

  // Enable currentSessionOnly: only current running session logs are shown and exported
  logObj->setProperty("currentSessionOnly", true);
  QVERIFY(QMetaObject::invokeMethod(logObj.get(), "refresh"));

  const qint64 expectedCurrentCount = logSvc.filteredEventCount(QVariantMap{
      {QStringLiteral("sessionId"), logSvc.sessionId()}});
  QVERIFY(expectedCurrentCount >= 2);
  QCOMPARE(logObj->property("totalFilteredCount").toLongLong(),
           expectedCurrentCount);

  bool sawCurrentDeck = false;
  bool sawCurrentRt = false;
  for (const QVariant &v : logObj->property("rawLogs").toList()) {
    const QVariantMap row = v.toMap();
    const QString details = row.value("detailsJson").toString();
    QVERIFY(!details.contains(priorSessionTag));
    QVERIFY(details.contains(logSvc.sessionId()));
    if (row.value("message").toString() ==
        QStringLiteral("Current session deck log")) {
      sawCurrentDeck = true;
    } else if (row.value("message").toString() ==
               QStringLiteral("Current session realtime log")) {
      sawCurrentRt = true;
    }
  }
  QVERIFY(sawCurrentDeck);
  QVERIFY(sawCurrentRt);

  QVariant summaryVar;
  QVERIFY(QMetaObject::invokeMethod(logObj.get(), "activeFilterSummary",
                                    Q_RETURN_ARG(QVariant, summaryVar)));
  QVERIFY(summaryVar.toString().contains(QStringLiteral("Current Session")));

  const QString outFile = m_tempDir->path() + "/logview_current_session.jsonl";
  QVariant okVar;
  QVERIFY(QMetaObject::invokeMethod(
      logObj.get(), "performJsonlExport", Q_RETURN_ARG(QVariant, okVar),
      Q_ARG(QVariant, outFile),
      Q_ARG(QVariant, QStringLiteral("displayed"))));
  QCOMPARE(okVar.toBool(), true);

  QFile f(outFile);
  QVERIFY(f.open(QIODevice::ReadOnly | QIODevice::Text));
  QList<QByteArray> lines = f.readAll().split('\n');
  lines.removeAll(QByteArray());
  QCOMPARE(lines.size(), static_cast<int>(expectedCurrentCount));
  for (const QByteArray &line : lines) {
    const QJsonObject obj = QJsonDocument::fromJson(line).object();
    QCOMPARE(obj["details"].toObject()["session_id"].toString(),
             logSvc.sessionId());
  }
}

void TestOutputDeviceUi::testDarkPaletteAppliedToQuickDialogs() {
  const QPalette origPal = qGuiApp->palette();
  desk32::core::applyDarkConsoleTheme(*qGuiApp);

  QQmlComponent winComp(m_qmlEngine.get());
  winComp.setData(
      "import QtQuick\n"
      "import QtQuick.Controls\n"
      "import QtQuick.Dialogs\n"
      "ApplicationWindow {\n"
      "  width: 900; height: 700; visible: true\n"
      "  palette.window: '#10141B'\n"
      "  palette.windowText: '#DCE6F0'\n"
      "  palette.base: '#090C11'\n"
      "  palette.alternateBase: '#131820'\n"
      "  palette.text: '#DCE6F0'\n"
      "  palette.button: '#222A36'\n"
      "  palette.buttonText: '#E4EDF5'\n"
      "  palette.brightText: '#FFFFFF'\n"
      "  palette.light: '#171D26'\n"
      "  palette.midlight: '#2A3444'\n"
      "  palette.mid: '#323E50'\n"
      "  palette.dark: '#586A80'\n"
      "  palette.shadow: '#05070B'\n"
      "  palette.highlight: '#00B8D4'\n"
      "  palette.highlightedText: '#FFFFFF'\n"
      "  palette.placeholderText: '#6C7E91'\n"
      "  FileDialog { id: fd; popupType: Popup.Item }\n"
      "  FolderDialog { id: fld; popupType: Popup.Item }\n"
      "  FileDialog { id: fdDefault }\n"
      "  function openFileDlg() { fd.open() }\n"
      "  function openFolderDlg() { fld.open() }\n"
      "  function openDefaultFileDlg() { fdDefault.open() }\n"
      "  function closeDialogs() { fd.close(); fld.close(); fdDefault.close() }\n"
      "  function overlayBgColor(typeName) {\n"
      "    var overlay = Overlay.overlay\n"
      "    if (!overlay) return ''\n"
      "    for (var i = 0; i < overlay.children.length; ++i) {\n"
      "      var c = overlay.children[i]\n"
      "      if (c && c.visible && c.background && c.background.color !== undefined) {\n"
      "        return c.background.color.toString()\n"
      "      }\n"
      "    }\n"
      "    return ''\n"
      "  }\n"
      "}\n",
      QUrl(QStringLiteral("qrc:/test_dark_dialogs.qml")));
  QVERIFY2(winComp.isReady(), qPrintable(winComp.errorString()));
  std::unique_ptr<QObject> winObj(winComp.create());
  QVERIFY(winObj != nullptr);

  QVERIFY(QMetaObject::invokeMethod(winObj.get(), "openFileDlg"));
  QTest::qWait(50);

  const QColor fileBg = QColor([&]() {
    QVariant v;
    QMetaObject::invokeMethod(winObj.get(), "overlayBgColor",
                              Q_RETURN_ARG(QVariant, v),
                              Q_ARG(QVariant, QStringLiteral("file")));
    return v.toString();
  }());
  qInfo() << "FileDialog(Popup.Item) background color:" << fileBg.name()
          << "topLevelWindows:" << qGuiApp->topLevelWindows().size();
  QVERIFY2(fileBg.isValid(), "No visible FileDialog overlay found");
  QVERIFY2(fileBg.lightnessF() < 0.25,
           qPrintable(QString("Expected dark FileDialog bg, got %1").arg(fileBg.name())));

  QVERIFY(QMetaObject::invokeMethod(winObj.get(), "closeDialogs"));
  QTest::qWait(20);

  QVERIFY(QMetaObject::invokeMethod(winObj.get(), "openFolderDlg"));
  QTest::qWait(50);
  const QColor folderBg = QColor([&]() {
    QVariant v;
    QMetaObject::invokeMethod(winObj.get(), "overlayBgColor",
                              Q_RETURN_ARG(QVariant, v),
                              Q_ARG(QVariant, QStringLiteral("folder")));
    return v.toString();
  }());
  qInfo() << "FolderDialog(Popup.Item) background color:" << folderBg.name();
  QVERIFY2(folderBg.isValid(), "No visible FolderDialog overlay found");
  QVERIFY2(folderBg.lightnessF() < 0.25,
           qPrintable(QString("Expected dark FolderDialog bg, got %1").arg(folderBg.name())));

  QVERIFY(QMetaObject::invokeMethod(winObj.get(), "closeDialogs"));
  QTest::qWait(20);

  QVERIFY(QMetaObject::invokeMethod(winObj.get(), "openDefaultFileDlg"));
  QTest::qWait(50);
  QColor defaultPopupBg;
  QColor defaultPopupHeaderBg;
  QColor defaultPopupFooterBg;
  QColor defaultPopupText;
  for (QWindow *w : qGuiApp->topLevelWindows()) {
    if (!w || !w->isVisible() || w == winObj.get()) continue;
    if (auto *qw = qobject_cast<QQuickWindow *>(w)) {
      std::function<void(QQuickItem *)> inspectWin = [&](QQuickItem *it) {
        if (!it) return;
        if (QObject *bgObj = it->property("background").value<QObject *>()) {
          const QVariant col = bgObj->property("color");
          if (col.isValid() && !defaultPopupBg.isValid()) {
            defaultPopupBg = col.value<QColor>();
            defaultPopupText = it->property("palette").value<QPalette>().color(QPalette::Text);
          }
        }
        if (QObject *hdrObj = it->property("header").value<QObject *>()) {
          if (QObject *hbg = hdrObj->property("background").value<QObject *>()) {
            const QVariant col = hbg->property("color");
            if (col.isValid()) defaultPopupHeaderBg = col.value<QColor>();
          } else {
            const QVariant col = hdrObj->property("color");
            if (col.isValid()) defaultPopupHeaderBg = col.value<QColor>();
          }
        }
        if (QObject *ftrObj = it->property("footer").value<QObject *>()) {
          const QVariant col = ftrObj->property("color");
          if (col.isValid()) defaultPopupFooterBg = col.value<QColor>();
        }
        for (QQuickItem *ch : it->childItems()) {
          inspectWin(ch);
        }
      };
      inspectWin(qw->contentItem());
    }
  }
  qInfo() << "Default FileDialog topLevelWindows:" << qGuiApp->topLevelWindows().size()
          << "popupBg:" << defaultPopupBg.name()
          << "headerBg:" << defaultPopupHeaderBg.name()
          << "footerBg:" << defaultPopupFooterBg.name()
          << "textFg:" << defaultPopupText.name();
  QVERIFY2(defaultPopupBg.isValid() && defaultPopupBg.lightnessF() < 0.25,
           qPrintable(QString("Expected dark popup FileDialog bg, got %1").arg(defaultPopupBg.name())));
  QVERIFY2(defaultPopupHeaderBg.isValid() && defaultPopupHeaderBg.lightnessF() < 0.25,
           qPrintable(QString("Expected dark popup FileDialog header, got %1").arg(defaultPopupHeaderBg.name())));
  QVERIFY2(defaultPopupFooterBg.isValid() && defaultPopupFooterBg.lightnessF() < 0.25,
           qPrintable(QString("Expected dark popup FileDialog footer, got %1").arg(defaultPopupFooterBg.name())));
  QVERIFY(defaultPopupText.isValid() && defaultPopupText.lightnessF() > 0.7);

  QVERIFY(QMetaObject::invokeMethod(winObj.get(), "closeDialogs"));

  auto hasVisiblePopupWindow = [&]() {
    for (QWindow *w : qGuiApp->topLevelWindows()) {
      if (w && w != winObj.get() && w->isVisible()) {
        return true;
      }
    }
    return false;
  };
  QElapsedTimer closeTimer;
  closeTimer.start();
  while (hasVisiblePopupWindow() && closeTimer.elapsed() < 2000) {
    QCoreApplication::processEvents();
    QTest::qWait(10);
  }
  if (hasVisiblePopupWindow()) {
    qWarning() << "Timed out waiting for FileDialog popup window to hide; topLevelWindows:"
               << qGuiApp->topLevelWindows().size();
  }

  // Also verify Main.qml compiles cleanly with dark palette properties
  QQmlComponent mainComp(m_qmlEngine.get(),
                         QUrl::fromLocalFile(QStringLiteral(DESK32_SOURCE_DIR "/qml/Main.qml")));
  QVERIFY2(mainComp.isReady(), qPrintable(mainComp.errorString()));

  winObj.reset();
  QElapsedTimer destroyTimer;
  destroyTimer.start();
  while (!qGuiApp->topLevelWindows().isEmpty() && destroyTimer.elapsed() < 2000) {
    QCoreApplication::processEvents();
    QTest::qWait(10);
  }
  if (!qGuiApp->topLevelWindows().isEmpty()) {
    qWarning() << "Timed out waiting for test windows to be destroyed; remaining topLevelWindows:"
               << qGuiApp->topLevelWindows().size();
  }
  QCoreApplication::processEvents();
  qGuiApp->setPalette(origPal);
}

QTEST_MAIN(TestOutputDeviceUi)
#include "test_output_device_ui.moc"
