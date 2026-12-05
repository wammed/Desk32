#include <QtTest/QtTest>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <QTemporaryDir>

#include "core/EngineController.hpp"
#include "core/SettingsManager.hpp"
#include "core/log/LogErrorCodes.hpp"
#include "core/log/LogService.hpp"
#include "engine/dsp/AlgorithmicReverb.hpp"
#include "engine/dsp/HighLowPassFilter.hpp"
#include "engine/preset/BuiltInDspPresets.hpp"
#include "engine/preset/DspPresetSerializer.hpp"
#include "engine/preset/PresetManager.hpp"
#include "engine/render/RenderEngine.hpp"
#include "engine/render/RenderSequenceManager.hpp"
#include "engine/workspace/WorkspaceManager.hpp"

#include <cmath>
#include <memory>
#include <vector>

using namespace desk32::core;
using namespace desk32::engine::preset;

namespace {

/// Measure effective RT60 (seconds) via Schroeder backward-integration (T30: -5 dB to -35 dB extrapolated x2)
double measureReverbRt60(double sampleRate, double size, double decayS, double damping) {
    AlgorithmicReverb rev;
    rev.configure(sampleRate, size, damping, 1.0, 0.0, true, true, decayS);

    const size_t totalFrames = static_cast<size_t>(std::ceil(std::max(1.5, decayS * 2.2) * sampleRate));
    std::vector<double> irSq(totalFrames, 0.0);
    for (size_t i = 0; i < totalFrames; ++i) {
        double l = (i == 0) ? 1.0 : 0.0;
        double r = (i == 0) ? 1.0 : 0.0;
        rev.process(l, r);
        irSq[i] = 0.5 * (l * l + r * r);
    }

    // Backward cumulative energy integration (Schroeder curve)
    std::vector<double> schroeder(totalFrames, 0.0);
    double acc = 0.0;
    for (size_t k = totalFrames; k > 0; --k) {
        acc += irSq[k - 1];
        schroeder[k - 1] = acc;
    }
    if (schroeder[0] <= 1e-18) return 0.0;

    size_t idx5 = 0;
    size_t idx35 = 0;
    bool found5 = false;
    bool found35 = false;
    const double e0 = schroeder[0];
    for (size_t i = 0; i < totalFrames; ++i) {
        const double db = 10.0 * std::log10(std::max(1e-24, schroeder[i] / e0));
        if (!found5 && db <= -5.0) {
            idx5 = i;
            found5 = true;
        }
        if (found5 && !found35 && db <= -35.0) {
            idx35 = i;
            found35 = true;
            break;
        }
    }
    if (!found5 || !found35 || idx35 <= idx5) return 0.0;
    const double t30Sec = static_cast<double>(idx35 - idx5) / sampleRate;
    return t30Sec * 2.0;
}

} // namespace

class TestDspPresets : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void cleanupTestCase();

    // P1: Data model & JSON validation
    void testP1RoundTripAllDspAndGlobal();
    void testP1ClampingDefaultsOverflowUnknownsAndVersionRejection();
    void testP1SerializerStructuralRejections();
    void testP1PresetManagerScanLogsRejectedFiles();
    void testP1UserPresetPersistenceOverwriteRenameAndIsolation();
    void testP1LegacyV1Migration();

    // P4: DSP additions (18 dB/oct HPF/LPF & Reverb Decay / Pre-delay 200 ms)
    void testP4Filter18DbPerOctaveResponse();
    void testP4ReverbDecayConversionRt60Measurement();
    void testP4ReverbPredelay200Ms();

    // P2: All 48 Built-in Presets exhaustive verification
    void testP2All48BuiltInPresetsExhaustive();

    // P3: Atomic Global & Per-DSP application, exclusions, failure preservation, Render sync
    void testP3GlobalAndPerDspApplicationAndExclusions();
    void testP3InvalidFilePreservesPriorState();
    void testP3RenderPathReflectsGlobalPreset();
    void testListeningPresetUserApplyPersistAndIsolation();

private:
    std::unique_ptr<QTemporaryDir> m_tempDir;
};

void TestDspPresets::initTestCase() {
    m_tempDir = std::make_unique<QTemporaryDir>();
    QVERIFY(m_tempDir->isValid());
    desk32::core::log::LogService::instance().start(m_tempDir->filePath(QStringLiteral("test_dsp_presets_log.db")));
    PresetManager::instance().setCustomRootPath(m_tempDir->filePath(QStringLiteral("presets")));
    desk32::engine::workspace::WorkspaceManager::instance().setConfigFilePathForTesting(
        m_tempDir->filePath(QStringLiteral("workspaces.json")));
    desk32::engine::workspace::WorkspaceManager::instance().resetForTesting();
}

void TestDspPresets::cleanupTestCase() {
    desk32::engine::render::RenderEngine::instance().stop();
    desk32::engine::workspace::WorkspaceManager::instance().resetForTesting();
    desk32::engine::render::RenderSequenceManager::instance().close();
    desk32::core::log::LogService::instance().stop();
    SettingsManager::instance().resetForTesting();
    m_tempDir.reset();
}

void TestDspPresets::testP1RoundTripAllDspAndGlobal() {
    // Test round-trip for Global and all 7 Per-DSP kinds
    {
        DspPresetDocument orig = BuiltInDspPresets::allPresets().at(1); // Vocal Forward
        orig.isFactory = false;
        const QByteArray bytes = DspPresetSerializer::toJsonBytes(orig);

        DspPresetDocument parsed;
        PresetValidationReport rep;
        QVERIFY2(DspPresetSerializer::fromJsonBytes(bytes, parsed, rep),
                 qPrintable(rep.errorMessage));
        QVERIFY(rep.ok);
        QVERIFY(!rep.hasWarnings());
        QCOMPARE(parsed.kind, DspPresetKind::Global);
        QCOMPARE(parsed.id, orig.id);
        QCOMPARE(parsed.name, orig.name);
        QCOMPARE(parsed.scope, DspPresetScope::Chain);
        QVERIFY(DspPresetSerializer::isGlobalStateEqual(orig.global, parsed.global, 1e-6));
    }

    for (size_t i = 0; i < kDspPresetTargetCount; ++i) {
        const auto target = static_cast<DspPresetTarget>(i);
        const auto list = BuiltInDspPresets::presetsFor(DspPresetKind::PerDsp, target);
        QVERIFY(list.size() >= 2);
        const DspPresetDocument& orig = list[1]; // Non-unity preset
        const QByteArray bytes = DspPresetSerializer::toJsonBytes(orig);

        DspPresetDocument parsed;
        PresetValidationReport rep;
        QVERIFY2(DspPresetSerializer::fromJsonBytes(bytes, parsed, rep),
                 qPrintable(rep.errorMessage));
        QVERIFY(rep.ok);
        QVERIFY(!rep.hasWarnings());
        QCOMPARE(parsed.kind, DspPresetKind::PerDsp);
        QCOMPARE(parsed.target, target);
        QCOMPARE(parsed.scope, target == DspPresetTarget::Peq ? DspPresetScope::MasteringChain : DspPresetScope::Chain);
        QVERIFY(DspPresetSerializer::isGlobalStateEqual(orig.global, parsed.global, 1e-6));
    }
}

void TestDspPresets::testP1ClampingDefaultsOverflowUnknownsAndVersionRejection() {
    // 1. Out-of-range clamp + unknown key preservation + unknown enum fallback + PEQ >16 overflow + legacy created/modified
    QJsonObject peqObj;
    peqObj.insert(QStringLiteral("preamp_db"), 99.0); // clamp -> +24
    peqObj.insert(QStringLiteral("custom_vendor_meta"), QStringLiteral("keep_me"));
    QJsonArray leftBands;
    for (int i = 0; i < 18; ++i) {
        QJsonObject b;
        b.insert(QStringLiteral("freq_hz"), i == 0 ? 5.0 : 1000.0); // clamp -> 10.0
        b.insert(QStringLiteral("gain_db"), i == 0 ? -50.0 : 1.0);  // clamp -> -24.0
        b.insert(QStringLiteral("q"), i == 0 ? 100.0 : 1.0);        // clamp -> 20.0
        b.insert(QStringLiteral("type"), i == 1 ? QStringLiteral("mystery_filter") : QStringLiteral("peak"));
        b.insert(QStringLiteral("enabled"), true);
        leftBands.append(b);
    }
    QJsonObject leftSide;
    leftSide.insert(QStringLiteral("bands"), leftBands);
    peqObj.insert(QStringLiteral("left"), leftSide);
    // Intentionally omit `right` to test missing-field Unity default補完

    QJsonObject docObj;
    docObj.insert(QStringLiteral("format"), QString::fromLatin1(kDspPresetFormat));
    docObj.insert(QStringLiteral("version"), kDspPresetCurrentVersion);
    docObj.insert(QStringLiteral("kind"), QStringLiteral("per-dsp"));
    docObj.insert(QStringLiteral("id"), QStringLiteral("test.peq.edge"));
    docObj.insert(QStringLiteral("name"), QStringLiteral("Edge PEQ"));
    docObj.insert(QStringLiteral("scope"), QStringLiteral("mastering-chain"));
    docObj.insert(QStringLiteral("target"), QStringLiteral("peq"));
    docObj.insert(QStringLiteral("created"), QStringLiteral("2026-11-27T01:00:00Z"));
    docObj.insert(QStringLiteral("modified"), QStringLiteral("2026-11-27T02:00:00Z"));
    docObj.insert(QStringLiteral("top_unknown"), 42);
    docObj.insert(QStringLiteral("dsp"), peqObj);

    DspPresetDocument parsed;
    PresetValidationReport rep;
    QVERIFY(DspPresetSerializer::fromJson(docObj, parsed, rep));
    QVERIFY(rep.ok);
    QCOMPARE(parsed.global.peq.preampDb, 24.0);
    QCOMPARE(parsed.global.peq.leftBands[0].freqHz, 10.0);
    QCOMPARE(parsed.global.peq.leftBands[0].gainDb, -24.0);
    QCOMPARE(parsed.global.peq.leftBands[0].q, 20.0);
    QCOMPARE(parsed.global.peq.leftBands[1].type, BiquadFilterType::Peak);
    QCOMPARE(parsed.global.peq.overflowLeft.size(), size_t(2));
    QCOMPARE(rep.peqOverflowLeft, size_t(2));
    QVERIFY(!rep.clampedFields.isEmpty());
    QVERIFY(!rep.unknownEnumFields.isEmpty());
    QVERIFY(!rep.unknownKeys.isEmpty());
    QVERIFY(!rep.missingDefaultedFields.isEmpty());
    QCOMPARE(parsed.createdAt, QStringLiteral("2026-11-27T01:00:00Z"));
    QCOMPARE(parsed.modifiedAt, QStringLiteral("2026-11-27T02:00:00Z"));

    // Verify unknown keys & overflow survive re-serialization
    const QJsonObject reOut = DspPresetSerializer::toJson(parsed);
    QCOMPARE(reOut.value(QStringLiteral("top_unknown")).toInt(), 42);
    QCOMPARE(reOut.value(QStringLiteral("dsp")).toObject().value(QStringLiteral("custom_vendor_meta")).toString(),
             QStringLiteral("keep_me"));
    QCOMPARE(reOut.value(QStringLiteral("dsp")).toObject()
                 .value(QStringLiteral("left")).toObject()
                 .value(QStringLiteral("bands")).toArray().size(),
             18);
    QVERIFY(reOut.contains(QStringLiteral("created_at")));
    QVERIFY(reOut.contains(QStringLiteral("modified_at")));

    // 2. Unknown HPF slope enum falls back to 12 dB/oct + reports
    QJsonObject hpfDoc;
    hpfDoc.insert(QStringLiteral("format"), QString::fromLatin1(kDspPresetFormat));
    hpfDoc.insert(QStringLiteral("version"), kDspPresetCurrentVersion);
    hpfDoc.insert(QStringLiteral("kind"), QStringLiteral("per-dsp"));
    hpfDoc.insert(QStringLiteral("id"), QStringLiteral("test.hpf.badslope"));
    hpfDoc.insert(QStringLiteral("name"), QStringLiteral("Bad Slope"));
    hpfDoc.insert(QStringLiteral("scope"), QStringLiteral("chain"));
    hpfDoc.insert(QStringLiteral("target"), QStringLiteral("hpf"));
    QJsonObject hpfDsp;
    hpfDsp.insert(QStringLiteral("cutoff_hz"), 80.0);
    hpfDsp.insert(QStringLiteral("q"), 0.8);
    hpfDsp.insert(QStringLiteral("slope_db_oct"), 36); // invalid
    hpfDoc.insert(QStringLiteral("dsp"), hpfDsp);
    DspPresetDocument hpfParsed;
    PresetValidationReport hpfRep;
    QVERIFY(DspPresetSerializer::fromJson(hpfDoc, hpfParsed, hpfRep));
    QCOMPARE(hpfParsed.global.hpf.slopeDbOct, 12);
    QVERIFY(!hpfRep.unknownEnumFields.isEmpty());

    // 3. Unsupported future version rejected
    QJsonObject badVer = docObj;
    badVer.insert(QStringLiteral("version"), 99);
    DspPresetDocument badParsed;
    PresetValidationReport badRep;
    QVERIFY(!DspPresetSerializer::fromJson(badVer, badParsed, badRep));
    QVERIFY(!badRep.ok);
    QVERIFY(!badRep.errorMessage.isEmpty());

    // 4. Listening Correction scope rejected for Mastering Chain presets (§11.1)
    QJsonObject lcScope = docObj;
    lcScope.insert(QStringLiteral("scope"), QStringLiteral("listening-correction"));
    QVERIFY(!DspPresetSerializer::fromJson(lcScope, badParsed, badRep));
    QVERIFY(!badRep.ok);
}

void TestDspPresets::testP1SerializerStructuralRejections() {
    auto makeValidGlobal = []() {
        return DspPresetSerializer::toJson(BuiltInDspPresets::globalUnity());
    };
    auto makeValidPerDsp = [](DspPresetTarget t) {
        const auto presets = BuiltInDspPresets::presetsFor(DspPresetKind::PerDsp, t);
        return DspPresetSerializer::toJson(presets.front());
    };

    auto expectRejectedBytes = [](const QByteArray& raw, const QString& expectedSubstr, const char* label) {
        DspPresetDocument doc;
        PresetValidationReport rep;
        QVERIFY2(!DspPresetSerializer::fromJsonBytes(raw, doc, rep), label);
        QVERIFY2(!rep.ok, label);
        QVERIFY2(!rep.errorMessage.isEmpty(), label);
        QVERIFY2(rep.errorMessage.contains(expectedSubstr, Qt::CaseInsensitive),
                 qPrintable(QStringLiteral("[%1] expected '%2' in errorMessage: '%3'")
                                .arg(QString::fromUtf8(label), expectedSubstr, rep.errorMessage)));
    };

    auto expectRejectedObj = [](const QJsonObject& obj, const QString& expectedSubstr, const char* label) {
        DspPresetDocument doc;
        PresetValidationReport rep;
        QVERIFY2(!DspPresetSerializer::fromJson(obj, doc, rep), label);
        QVERIFY2(!rep.ok, label);
        QVERIFY2(!rep.errorMessage.isEmpty(), label);
        QVERIFY2(rep.errorMessage.contains(expectedSubstr, Qt::CaseInsensitive),
                 qPrintable(QStringLiteral("[%1] expected '%2' in errorMessage: '%3'")
                                .arg(QString::fromUtf8(label), expectedSubstr, rep.errorMessage)));
    };

    // 1. Corrupted JSON syntax and non-object JSON roots
    expectRejectedBytes(QByteArrayLiteral("{ \"format\": \"desk32-dsp-preset\", \"version\": 2, "),
                        QStringLiteral("Invalid preset JSON"), "truncated_json");
    expectRejectedBytes(QByteArrayLiteral(""),
                        QStringLiteral("Invalid preset JSON"), "empty_bytes");
    expectRejectedBytes(QByteArrayLiteral("[1, 2, 3]"),
                        QStringLiteral("root value must be an object"), "json_array_root");
    expectRejectedBytes(QByteArrayLiteral("\"not-an-object\""),
                        QStringLiteral("Invalid preset JSON"), "json_string_root");

    // 2. Format missing / mismatch / wrong type
    {
        QJsonObject obj = makeValidGlobal();
        obj.remove(QStringLiteral("format"));
        expectRejectedObj(obj, QStringLiteral("Unsupported preset format"), "missing_format");
    }
    {
        QJsonObject obj = makeValidGlobal();
        obj.insert(QStringLiteral("format"), QStringLiteral("unknown-preset-format"));
        expectRejectedObj(obj, QStringLiteral("Unsupported preset format"), "wrong_format");
    }
    {
        QJsonObject obj = makeValidGlobal();
        obj.insert(QStringLiteral("format"), 123);
        expectRejectedObj(obj, QStringLiteral("Unsupported preset format"), "numeric_format");
    }

    // 3. Version missing / non-numeric / unsupported (only version == 2 is accepted)
    {
        QJsonObject obj = makeValidGlobal();
        obj.remove(QStringLiteral("version"));
        expectRejectedObj(obj, QStringLiteral("Missing or non-numeric preset 'version'"), "missing_version");
    }
    {
        QJsonObject obj = makeValidGlobal();
        obj.insert(QStringLiteral("version"), QStringLiteral("2"));
        expectRejectedObj(obj, QStringLiteral("Missing or non-numeric preset 'version'"), "string_version");
    }
    {
        QJsonObject obj = makeValidGlobal();
        obj.insert(QStringLiteral("version"), QJsonValue::Null);
        expectRejectedObj(obj, QStringLiteral("Missing or non-numeric preset 'version'"), "null_version");
    }
    {
        QJsonObject obj = makeValidGlobal();
        obj.insert(QStringLiteral("version"), true);
        expectRejectedObj(obj, QStringLiteral("Missing or non-numeric preset 'version'"), "bool_version");
    }
    for (int unsupportedVer : {0, -1, 1, 3, 99}) {
        QJsonObject obj = makeValidGlobal();
        obj.insert(QStringLiteral("version"), unsupportedVer);
        DspPresetDocument doc;
        PresetValidationReport rep;
        QVERIFY(!DspPresetSerializer::fromJson(obj, doc, rep));
        QVERIFY(!rep.ok);
        QCOMPARE(rep.sourceVersion, unsupportedVer);
        QVERIFY2(rep.errorMessage.contains(QStringLiteral("Unsupported preset version")),
                 qPrintable(rep.errorMessage));
    }
    {
        QJsonObject obj = makeValidGlobal();
        obj.insert(QStringLiteral("version"), 2.5);
        expectRejectedObj(obj, QStringLiteral("Unsupported preset version"), "fractional_version");
    }
    {
        QJsonObject legacyBadVer;
        legacyBadVer.insert(QStringLiteral("category"), QStringLiteral("master_dsp"));
        legacyBadVer.insert(QStringLiteral("format_version"), 2);
        expectRejectedObj(legacyBadVer, QStringLiteral("Unsupported legacy preset version"), "legacy_bad_version");
    }

    // 4. Kind / Scope / Target invalid values and inconsistent combinations
    {
        QJsonObject obj = makeValidGlobal();
        obj.remove(QStringLiteral("kind"));
        expectRejectedObj(obj, QStringLiteral("Invalid preset kind"), "missing_kind");
    }
    {
        QJsonObject obj = makeValidGlobal();
        obj.insert(QStringLiteral("kind"), QStringLiteral("channel"));
        expectRejectedObj(obj, QStringLiteral("Invalid preset kind"), "unknown_kind");
    }
    {
        QJsonObject obj = makeValidGlobal();
        obj.remove(QStringLiteral("scope"));
        expectRejectedObj(obj, QStringLiteral("Invalid preset scope"), "missing_scope");
    }
    {
        QJsonObject obj = makeValidGlobal();
        obj.insert(QStringLiteral("scope"), QStringLiteral("monitor-only"));
        expectRejectedObj(obj, QStringLiteral("Invalid preset scope"), "unknown_scope");
    }
    {
        QJsonObject obj = makeValidGlobal();
        obj.insert(QStringLiteral("scope"), QStringLiteral("listening-correction"));
        expectRejectedObj(obj, QStringLiteral("listening-correction"), "global_listening_correction_scope");
    }
    {
        QJsonObject obj = makeValidPerDsp(DspPresetTarget::Peq);
        obj.insert(QStringLiteral("scope"), QStringLiteral("listening-correction"));
        expectRejectedObj(obj, QStringLiteral("listening-correction"), "peq_listening_correction_scope");
    }
    {
        QJsonObject obj = makeValidGlobal();
        obj.insert(QStringLiteral("target"), QStringLiteral("peq"));
        expectRejectedObj(obj, QStringLiteral("Global preset must have target 'all'"), "global_non_all_target");
    }
    {
        QJsonObject obj = makeValidGlobal();
        obj.remove(QStringLiteral("target"));
        expectRejectedObj(obj, QStringLiteral("Global preset must have target 'all'"), "global_missing_target");
    }
    {
        QJsonObject obj = makeValidGlobal();
        obj.insert(QStringLiteral("scope"), QStringLiteral("mastering-chain"));
        expectRejectedObj(obj, QStringLiteral("Global preset must have scope 'chain'"), "global_mastering_chain_scope");
    }
    {
        QJsonObject obj = makeValidPerDsp(DspPresetTarget::Peq);
        obj.insert(QStringLiteral("target"), QStringLiteral("all"));
        expectRejectedObj(obj, QStringLiteral("Unknown per-dsp target"), "per_dsp_all_target");
    }
    {
        QJsonObject obj = makeValidPerDsp(DspPresetTarget::Peq);
        obj.insert(QStringLiteral("target"), QStringLiteral("chorus"));
        expectRejectedObj(obj, QStringLiteral("Unknown per-dsp target"), "per_dsp_unknown_target");
    }
    {
        QJsonObject obj = makeValidPerDsp(DspPresetTarget::Peq);
        obj.insert(QStringLiteral("scope"), QStringLiteral("chain"));
        expectRejectedObj(obj, QStringLiteral("Per-DSP PEQ preset must have scope 'mastering-chain'"),
                          "per_dsp_peq_chain_scope");
    }
    for (DspPresetTarget nonPeqTarget : {DspPresetTarget::Geq, DspPresetTarget::Hpf,
                                         DspPresetTarget::Lpf, DspPresetTarget::Compressor,
                                         DspPresetTarget::Limiter, DspPresetTarget::Reverb}) {
        QJsonObject obj = makeValidPerDsp(nonPeqTarget);
        obj.insert(QStringLiteral("scope"), QStringLiteral("mastering-chain"));
        expectRejectedObj(obj, QStringLiteral("must have scope 'chain'"),
                          "per_dsp_non_peq_mastering_chain_scope");
    }

    // 5. Missing or non-object `dsp` payload (both Global and Per-DSP)
    {
        QJsonObject obj = makeValidGlobal();
        obj.remove(QStringLiteral("dsp"));
        expectRejectedObj(obj, QStringLiteral("Missing or non-object 'dsp' payload"), "global_missing_dsp");
    }
    {
        QJsonObject obj = makeValidPerDsp(DspPresetTarget::Compressor);
        obj.remove(QStringLiteral("dsp"));
        expectRejectedObj(obj, QStringLiteral("Missing or non-object 'dsp' payload"), "per_dsp_missing_dsp");
    }
    {
        QJsonObject obj = makeValidGlobal();
        obj.insert(QStringLiteral("dsp"), QJsonValue::Null);
        expectRejectedObj(obj, QStringLiteral("Missing or non-object 'dsp' payload"), "dsp_null");
    }
    {
        QJsonObject obj = makeValidGlobal();
        obj.insert(QStringLiteral("dsp"), QJsonArray{1, 2});
        expectRejectedObj(obj, QStringLiteral("Missing or non-object 'dsp' payload"), "dsp_array");
    }
    {
        QJsonObject obj = makeValidPerDsp(DspPresetTarget::Limiter);
        obj.insert(QStringLiteral("dsp"), QStringLiteral("not-an-object"));
        expectRejectedObj(obj, QStringLiteral("Missing or non-object 'dsp' payload"), "dsp_string");
    }
}

void TestDspPresets::testP1PresetManagerScanLogsRejectedFiles() {
    auto& pm = PresetManager::instance();
    const QString globalDir = pm.dspPresetDirectory(DspPresetKind::Global);
    const QString peqDir = pm.dspPresetDirectory(DspPresetKind::PerDsp, DspPresetTarget::Peq);

    QStringList createdFiles;
    auto writeRawFile = [&](const QString& dirPath, const QString& fileName, const QByteArray& data, QString& outPath) {
        outPath = dirPath + QLatin1Char('/') + fileName;
        QFile f(outPath);
        QVERIFY2(f.open(QIODevice::WriteOnly | QIODevice::Truncate), qPrintable(outPath));
        QCOMPARE(f.write(data), qint64(data.size()));
        f.close();
        createdFiles.append(outPath);
    };
    auto writeJsonFile = [&](const QString& dirPath, const QString& fileName, const QJsonObject& obj, QString& outPath) {
        writeRawFile(dirPath, fileName, QJsonDocument(obj).toJson(QJsonDocument::Indented), outPath);
    };

    // Write one valid user global preset to verify valid entries still appear alongside rejected ones
    QJsonObject validGlobalObj = DspPresetSerializer::toJson(BuiltInDspPresets::globalUnity());
    validGlobalObj.insert(QStringLiteral("id"), QStringLiteral("user.scan.valid"));
    validGlobalObj.insert(QStringLiteral("name"), QStringLiteral("Scan Valid Global"));
    validGlobalObj.insert(QStringLiteral("is_factory"), false);
    QString validGlobalPath;
    writeJsonFile(globalDir, QStringLiteral("scan_valid_global.json"), validGlobalObj, validGlobalPath);

    // 1. Corrupted JSON syntax in dsp/global
    QString badJsonPath;
    writeRawFile(
        globalDir, QStringLiteral("scan_bad_json.json"),
        QByteArrayLiteral("{ \"format\": \"desk32-dsp-preset\", \"version\": 2 "),
        badJsonPath);

    // 2. Format mismatch in dsp/global
    QJsonObject badFormatObj = validGlobalObj;
    badFormatObj.insert(QStringLiteral("format"), QStringLiteral("wrong-format"));
    QString badFormatPath;
    writeJsonFile(globalDir, QStringLiteral("scan_bad_format.json"), badFormatObj, badFormatPath);

    // 3. Version mismatch in dsp/global
    QJsonObject badVersionObj = validGlobalObj;
    badVersionObj.insert(QStringLiteral("version"), 3);
    QString badVersionPath;
    writeJsonFile(globalDir, QStringLiteral("scan_bad_version.json"), badVersionObj, badVersionPath);

    // 4. Missing dsp payload in dsp/global
    QJsonObject missingDspObj = validGlobalObj;
    missingDspObj.remove(QStringLiteral("dsp"));
    QString missingDspPath;
    writeJsonFile(globalDir, QStringLiteral("scan_missing_dsp.json"), missingDspObj, missingDspPath);

    // 5. Kind/scope/target inconsistency in dsp/peq (per-dsp PEQ with scope=chain)
    QJsonObject badComboObj = DspPresetSerializer::toJson(
        BuiltInDspPresets::presetsFor(DspPresetKind::PerDsp, DspPresetTarget::Peq).front());
    badComboObj.insert(QStringLiteral("id"), QStringLiteral("user.scan.badcombo"));
    badComboObj.insert(QStringLiteral("name"), QStringLiteral("Scan Bad Combo"));
    badComboObj.insert(QStringLiteral("is_factory"), false);
    badComboObj.insert(QStringLiteral("scope"), QStringLiteral("chain"));
    QString badComboPath;
    writeJsonFile(peqDir, QStringLiteral("scan_bad_combo.json"), badComboObj, badComboPath);

    // 6. Structurally valid GEQ preset placed in dsp/peq (directory target mismatch)
    QJsonObject wrongTargetObj = DspPresetSerializer::toJson(
        BuiltInDspPresets::presetsFor(DspPresetKind::PerDsp, DspPresetTarget::Geq).front());
    wrongTargetObj.insert(QStringLiteral("id"), QStringLiteral("user.scan.wrongtarget"));
    wrongTargetObj.insert(QStringLiteral("name"), QStringLiteral("Scan Wrong Target"));
    wrongTargetObj.insert(QStringLiteral("is_factory"), false);
    QString wrongTargetPath;
    writeJsonFile(peqDir, QStringLiteral("scan_wrong_target.json"), wrongTargetObj, wrongTargetPath);

    // Trigger scans
    const auto globalList = pm.listDspPresets(DspPresetKind::Global);
    const auto peqList = pm.listDspPresets(DspPresetKind::PerDsp, DspPresetTarget::Peq);

    // Verify valid global preset is listed and none of the rejected presets appear
    bool foundValidGlobal = false;
    for (const auto& s : globalList) {
        if (s.id == QLatin1String("user.scan.valid")) {
            foundValidGlobal = true;
        }
        QVERIFY(s.name != QLatin1String("scan_bad_json"));
        QVERIFY(s.name != QLatin1String("scan_bad_format"));
        QVERIFY(s.name != QLatin1String("scan_bad_version"));
        QVERIFY(s.name != QLatin1String("scan_missing_dsp"));
    }
    QVERIFY(foundValidGlobal);
    for (const auto& s : peqList) {
        QVERIFY(s.id != QLatin1String("user.scan.badcombo"));
        QVERIFY(s.id != QLatin1String("user.scan.wrongtarget"));
    }

    // Flush LogService and assert every rejected file left an explicit Log entry with errorMessage
    desk32::core::log::LogService::instance().flush();

    auto verifyRejectionLogged = [](const QString& filePath, const QString& expectedErrorSubstr) {
        desk32::core::log::LogFilter f;
        f.category = "PresetManagement";
        f.status = "Failed";
        f.target = filePath.toStdString();
        const auto logs = desk32::core::log::LogService::instance().queryLogs(f);
        QVERIFY2(!logs.empty(), qPrintable(QStringLiteral("No log found for rejected file: %1").arg(filePath)));

        bool matched = false;
        for (const auto& ev : logs) {
            if (ev.operation != "ScanDspPresets") continue;
            QCOMPARE(ev.errorCode, desk32::core::log::ErrorCode::PresetParseFailed);
            const QString msg = QString::fromStdString(ev.message);
            const QString details = QString::fromStdString(ev.detailsJson);
            QVERIFY2(msg.contains(expectedErrorSubstr, Qt::CaseInsensitive),
                     qPrintable(QStringLiteral("Log message '%1' did not contain '%2'")
                                    .arg(msg, expectedErrorSubstr)));
            QVERIFY2(details.contains(expectedErrorSubstr, Qt::CaseInsensitive),
                     qPrintable(QStringLiteral("Log details '%1' did not contain '%2'")
                                    .arg(details, expectedErrorSubstr)));
            matched = true;
            break;
        }
        QVERIFY2(matched, qPrintable(QStringLiteral("No ScanDspPresets log matched for: %1").arg(filePath)));
    };

    verifyRejectionLogged(badJsonPath, QStringLiteral("Invalid preset JSON"));
    verifyRejectionLogged(badFormatPath, QStringLiteral("Unsupported preset format"));
    verifyRejectionLogged(badVersionPath, QStringLiteral("Unsupported preset version 3"));
    verifyRejectionLogged(missingDspPath, QStringLiteral("Missing or non-object 'dsp' payload"));
    verifyRejectionLogged(badComboPath, QStringLiteral("Per-DSP PEQ preset must have scope 'mastering-chain'"));
    verifyRejectionLogged(wrongTargetPath, QStringLiteral("Preset target mismatch"));

    // Clean up temporary scan test files
    for (const QString& path : createdFiles) {
        QFile::remove(path);
    }
}

void TestDspPresets::testP1UserPresetPersistenceOverwriteRenameAndIsolation() {
    auto& pm = PresetManager::instance();

    // Save new Global user preset
    DspPresetDocument doc;
    doc.kind = DspPresetKind::Global;
    doc.scope = DspPresetScope::Chain;
    doc.name = QStringLiteral("My Studio Master");
    doc.global = GlobalDspPresetData::unity();
    doc.global.setNodeEnabled(DspPresetTarget::Hpf, true);
    doc.global.hpf = {55.0, 0.75, 18, {}};

    QString err;
    QVERIFY2(pm.saveUserDspPreset(doc, false, &err), qPrintable(err));
    const QString savedId = doc.id;
    QVERIFY(!savedId.isEmpty());

    // Refuses silent overwrite when overwrite=false
    QVERIFY(!pm.saveUserDspPreset(doc, false, &err));
    QVERIFY(pm.saveUserDspPreset(doc, true, &err));

    // Refuses overwriting built-in preset
    DspPresetDocument builtInAttempt = doc;
    builtInAttempt.id.clear();
    builtInAttempt.name = QStringLiteral("Unity");
    QVERIFY(!pm.saveUserDspPreset(builtInAttempt, true, &err));
    QVERIFY(!pm.deleteUserDspPreset(DspPresetKind::Global, DspPresetTarget::Peq, QStringLiteral("builtin.global.unity"), &err));

    // Rename preserves immutable `id`
    QVERIFY2(pm.renameUserDspPreset(DspPresetKind::Global, DspPresetTarget::Peq,
                                    savedId, QStringLiteral("My Studio Master v2"), false, &err),
             qPrintable(err));
    DspPresetDocument loaded;
    PresetValidationReport rep;
    QVERIFY(pm.loadDspPreset(DspPresetKind::Global, DspPresetTarget::Peq, savedId, loaded, rep));
    QCOMPARE(loaded.id, savedId);
    QCOMPARE(loaded.name, QStringLiteral("My Studio Master v2"));
    QCOMPARE(loaded.global.hpf.slopeDbOct, 18);

    // Listening Correction files live in a completely separate directory from PEQ
    QVERIFY(pm.dspPresetDirectory(DspPresetKind::PerDsp, DspPresetTarget::Peq) !=
            pm.categoryDirectory(QString::fromLatin1(PresetCategories::ListeningCorrection)));

    // Clean delete
    QVERIFY(pm.deleteUserDspPreset(DspPresetKind::Global, DspPresetTarget::Peq, savedId, &err));
}

void TestDspPresets::testP1LegacyV1Migration() {
    QJsonObject v1;
    v1.insert(QStringLiteral("category"), QStringLiteral("master_dsp"));
    v1.insert(QStringLiteral("name"), QStringLiteral("Legacy Warm"));
    v1.insert(QStringLiteral("format_version"), 1);
    QJsonObject comp;
    comp.insert(QStringLiteral("enabled"), true);
    comp.insert(QStringLiteral("threshold_db"), -16.0);
    comp.insert(QStringLiteral("ratio"), 2.5);
    v1.insert(QStringLiteral("compressor"), comp);
    QJsonObject lim;
    lim.insert(QStringLiteral("enabled"), true);
    lim.insert(QStringLiteral("ceiling_db"), -0.5);
    lim.insert(QStringLiteral("release_ms"), 60.0);
    v1.insert(QStringLiteral("limiter"), lim);

    DspPresetDocument parsed;
    PresetValidationReport rep;
    QVERIFY(DspPresetSerializer::fromJson(v1, parsed, rep));
    QVERIFY(rep.ok);
    QVERIFY(rep.migratedFromLegacy);
    QCOMPARE(parsed.version, kDspPresetCurrentVersion);
    QVERIFY(parsed.global.isNodeEnabled(DspPresetTarget::Compressor));
    QCOMPARE(parsed.global.compressor.thresholdDb, -16.0);
    QCOMPARE(parsed.global.limiter.ceilingDbfs, -0.5);
}

void TestDspPresets::testP4Filter18DbPerOctaveResponse() {
    // Verify 18 dB/oct HPF (Vocal Cut: 120 Hz, Q=0.80) and LPF (Tape Soft: 14 kHz, Q=0.85)
    constexpr double sr = 48000.0;

    HighLowPassFilter hpf12, hpf18, hpf24;
    hpf12.configure(sr, 200.0, 20000.0, HighLowPassFilter::FilterSlope::Slope12dB, HighLowPassFilter::FilterSlope::Slope12dB, 0.71, 0.71);
    hpf18.configure(sr, 200.0, 20000.0, HighLowPassFilter::FilterSlope::Slope18dB, HighLowPassFilter::FilterSlope::Slope12dB, 0.71, 0.71);
    hpf24.configure(sr, 200.0, 20000.0, HighLowPassFilter::FilterSlope::Slope24dB, HighLowPassFilter::FilterSlope::Slope12dB, 0.71, 0.71);
    hpf12.setHpfEnabled(true); hpf12.setLpfEnabled(false);
    hpf18.setHpfEnabled(true); hpf18.setLpfEnabled(false);
    hpf24.setHpfEnabled(true); hpf24.setLpfEnabled(false);

    // Measure stopband slope between 50 Hz and 25 Hz (1 octave well below 200 Hz cutoff)
    const std::vector<double> freqs = {25.0, 50.0, 200.0, 2000.0};
    std::vector<double> r12, r18, r24;
    hpf12.calculateResponseCurve(freqs, r12);
    hpf18.calculateResponseCurve(freqs, r18);
    hpf24.calculateResponseCurve(freqs, r24);

    const double slope12 = r12[1] - r12[0]; // ~12 dB/oct
    const double slope18 = r18[1] - r18[0]; // ~18 dB/oct
    const double slope24 = r24[1] - r24[0]; // ~24 dB/oct

    qInfo("HPF measured stopband slopes (50Hz -> 25Hz): 12dB=%.2f, 18dB=%.2f, 24dB=%.2f dB/oct",
          slope12, slope18, slope24);
    QVERIFY2(std::abs(slope12 - 12.0) < 0.5, qPrintable(QString::number(slope12)));
    QVERIFY2(std::abs(slope18 - 18.0) < 0.5, qPrintable(QString::number(slope18)));
    QVERIFY2(std::abs(slope24 - 24.0) < 0.5, qPrintable(QString::number(slope24)));
    QVERIFY(std::abs(r18[3]) < 0.2); // Passband unity at 2 kHz

    // Also verify LPF 18 dB/oct stopband slope between 4 kHz and 8 kHz (cutoff = 1000 Hz)
    HighLowPassFilter lpf18;
    lpf18.configure(sr, 20.0, 1000.0, HighLowPassFilter::FilterSlope::Slope12dB, HighLowPassFilter::FilterSlope::Slope18dB, 0.71, 0.85);
    lpf18.setHpfEnabled(false);
    lpf18.setLpfEnabled(true);
    const std::vector<double> lpfFreqs = {100.0, 4000.0, 8000.0};
    std::vector<double> lr18;
    lpf18.calculateResponseCurve(lpfFreqs, lr18);
    const double lpfSlope18 = lr18[1] - lr18[2];
    qInfo("LPF 18dB/oct measured stopband slope (4kHz -> 8kHz): %.2f dB/oct", lpfSlope18);
    QVERIFY2(lpfSlope18 > 17.0 && lpfSlope18 < 21.0, qPrintable(QString::number(lpfSlope18)));
    QVERIFY(std::abs(lr18[0]) < 0.2); // Passband unity at 100 Hz
}

void TestDspPresets::testP4ReverbDecayConversionRt60Measurement() {
    struct Case {
        const char* name;
        double size;
        double decayS;
        double damping;
    };
    const Case cases[] = {
        {"Small Room", 0.25, 0.6, 0.60},
        {"Studio",     0.45, 1.1, 0.50},
        {"Hall",       0.85, 2.5, 0.40},
        {"Cathedral",  0.95, 4.2, 0.35},
    };

    for (const auto& c : cases) {
        const double measured = measureReverbRt60(48000.0, c.size, c.decayS, c.damping);
        const double relErr = std::abs(measured - c.decayS) / c.decayS;
        qInfo("Reverb RT60 [%s]: target=%.2fs, measured=%.3fs, relErr=%.1f%%",
              c.name, c.decayS, measured, relErr * 100.0);
        QVERIFY2(relErr <= 0.20,
                 qPrintable(QString("Reverb '%1' RT60 out of +/-20%% tolerance: target=%2, measured=%3")
                                .arg(c.name).arg(c.decayS).arg(measured)));
    }
}

void TestDspPresets::testP4ReverbPredelay200Ms() {
    // Verify 200 ms pre-delay at both 48 kHz and 192 kHz (not clamped to 100 ms)
    for (double sr : {48000.0, 192000.0}) {
        AlgorithmicReverb rev;
        rev.configure(sr, 0.5, 0.3, 1.0, 200.0, true, true, 1.0);
        QCOMPARE(rev.predelayMs(), 200.0);

        const size_t expectedDelay = static_cast<size_t>(std::ceil(sr * 0.200));
        size_t firstNonZero = 0;
        bool found = false;
        for (size_t i = 0; i < expectedDelay + 4096; ++i) {
            double l = (i == 0) ? 1.0 : 0.0;
            double r = (i == 0) ? 1.0 : 0.0;
            rev.process(l, r);
            if (!found && (std::abs(l) > 1e-6 || std::abs(r) > 1e-6)) {
                firstNonZero = i;
                found = true;
                break;
            }
        }
        QVERIFY(found);
        // Impulse arrives after pre-delay + shortest comb delay
        QVERIFY2(firstNonZero >= expectedDelay,
                 qPrintable(QString("sr=%1: firstNonZero=%2 < expectedDelay=%3")
                                .arg(sr).arg(firstNonZero).arg(expectedDelay)));
    }
}

void TestDspPresets::testP2All48BuiltInPresetsExhaustive() {
    const auto& all = BuiltInDspPresets::allPresets();
    QCOMPARE(all.size(), size_t(48));

    QSet<QString> seenIds;
    size_t globalCount = 0;
    std::array<size_t, kDspPresetTargetCount> perDspCounts{};

    for (const auto& doc : all) {
        QVERIFY2(!seenIds.contains(doc.id), qPrintable(QString("Duplicate id: %1").arg(doc.id)));
        seenIds.insert(doc.id);
        QVERIFY(doc.isFactory);

        // Strict in-range check per Appendix A.3-A.9
        QStringList violations;
        QVERIFY2(DspPresetSerializer::validateStrictInRange(doc, violations),
                 qPrintable(QString("%1 violations: %2").arg(doc.id, violations.join("; "))));

        // Zero-warning JSON round-trip check
        const QByteArray json = DspPresetSerializer::toJsonBytes(doc);
        DspPresetDocument parsed;
        PresetValidationReport rep;
        QVERIFY2(DspPresetSerializer::fromJsonBytes(json, parsed, rep),
                 qPrintable(QString("%1 parse error: %2").arg(doc.id, rep.errorMessage)));
        QVERIFY2(!rep.hasWarnings(),
                 qPrintable(QString("%1 warnings: %2").arg(doc.id, rep.warnings.join("; "))));
        QVERIFY(DspPresetSerializer::isGlobalStateEqual(doc.global, parsed.global, 1e-6));

        if (doc.kind == DspPresetKind::Global) {
            ++globalCount;
        } else {
            ++perDspCounts[static_cast<size_t>(doc.target)];
        }
    }

    QCOMPARE(globalCount, size_t(6));
    for (size_t i = 0; i < kDspPresetTargetCount; ++i) {
        QCOMPARE(perDspCounts[i], size_t(6));
    }

    // Verify Unity presets strictly match Appendix A.3-A.9 defaults
    const auto gUnity = BuiltInDspPresets::globalUnity();
    QVERIFY(DspPresetSerializer::isGlobalStateEqual(gUnity.global, GlobalDspPresetData::unity(), 1e-9));
    for (size_t i = 0; i < kDspPresetTargetCount; ++i) {
        QVERIFY(!gUnity.global.nodeEnabled[i]);
    }

    // Verify `BASS & TREBLE BOOST` name on GEQ and PEQ, and 18 dB/oct presets exist
    DspPresetDocument tmp;
    QVERIFY(BuiltInDspPresets::findPreset(DspPresetKind::PerDsp, DspPresetTarget::Geq,
                                          QStringLiteral("BASS & TREBLE BOOST"), tmp));
    QVERIFY(BuiltInDspPresets::findPreset(DspPresetKind::PerDsp, DspPresetTarget::Peq,
                                          QStringLiteral("BASS & TREBLE BOOST"), tmp));
    QVERIFY(BuiltInDspPresets::findPreset(DspPresetKind::PerDsp, DspPresetTarget::Hpf,
                                          QStringLiteral("Vocal Cut"), tmp));
    QCOMPARE(tmp.global.hpf.slopeDbOct, 18);
    QVERIFY(BuiltInDspPresets::findPreset(DspPresetKind::PerDsp, DspPresetTarget::Lpf,
                                          QStringLiteral("Tape Soft"), tmp));
    QCOMPARE(tmp.global.lpf.slopeDbOct, 18);
}

void TestDspPresets::testP3GlobalAndPerDspApplicationAndExclusions() {
    EngineController ctrl;
    QVERIFY(ctrl.initialize(true));

    // Set non-default excluded parameters before applying presets
    ctrl.setDspTrim(QStringLiteral("peq"), false, 2.5);
    ctrl.setDspTrim(QStringLiteral("compressor"), true, -3.0);
    ctrl.setMasterGain(0.75);
    ctrl.setGeqGlobalBypass(true);
    ctrl.setPeqGlobalBypass(true);
    ctrl.setListeningPreset(QStringLiteral("Harman Target"));

    // 1. Apply Global "Vocal Forward"
    QVERIFY(ctrl.applyGlobalDspPreset(QStringLiteral("Vocal Forward")));
    QVERIFY(!ctrl.isDspNodeBypassed(QStringLiteral("PEQ")));
    QVERIFY(ctrl.isDspNodeBypassed(QStringLiteral("GEQ")));
    QVERIFY(!ctrl.isDspNodeBypassed(QStringLiteral("Compressor")));
    QVERIFY(!ctrl.isDspNodeBypassed(QStringLiteral("Limiter")));
    QVERIFY(ctrl.isDspNodeBypassed(QStringLiteral("Reverb")));

    const QVariantMap flt = ctrl.getFilterParams();
    QCOMPARE(flt.value(QStringLiteral("hpfEnabled")).toBool(), true);
    QCOMPARE(flt.value(QStringLiteral("lpfEnabled")).toBool(), false);
    QCOMPARE(flt.value(QStringLiteral("hpfFrequency")).toDouble(), 75.0);
    QCOMPARE(flt.value(QStringLiteral("hpfSlopeDbOct")).toInt(), 12);

    const QVariantMap comp = ctrl.getCompressorParams();
    QCOMPARE(comp.value(QStringLiteral("thresholdDb")).toDouble(), -18.0);
    QCOMPARE(comp.value(QStringLiteral("ratio")).toDouble(), 2.5);

    const QVariantMap lim = ctrl.getLimiterParams();
    QCOMPARE(lim.value(QStringLiteral("ceilingDb")).toDouble(), -1.0);
    QCOMPARE(lim.value(QStringLiteral("releaseMs")).toDouble(), 80.0);

    // Verify excluded items remained 100% untouched
    QCOMPARE(ctrl.getDspTrim(QStringLiteral("peq"), false), 2.5);
    QCOMPARE(ctrl.getDspTrim(QStringLiteral("compressor"), true), -3.0);
    QVERIFY(std::abs(ctrl.masterGain() - 0.75) < 1e-6);
    QCOMPARE(ctrl.isGeqGlobalBypass(), true);
    QCOMPARE(ctrl.isPeqGlobalBypass(), true);
    QCOMPARE(ctrl.listeningPresetName(), QStringLiteral("Harman Target"));

    // 2. Apply Per-DSP HPF "Vocal Cut" (18 dB/oct) — node ON/OFF & other DSPs must remain untouched
    QVERIFY(ctrl.applyPerDspPreset(QStringLiteral("hpf"), QStringLiteral("Vocal Cut")));
    const QVariantMap fltAfter = ctrl.getFilterParams();
    QCOMPARE(fltAfter.value(QStringLiteral("hpfFrequency")).toDouble(), 120.0);
    QCOMPARE(fltAfter.value(QStringLiteral("hpfSlopeDbOct")).toInt(), 18);
    QVERIFY(std::abs(fltAfter.value(QStringLiteral("hpfQ")).toDouble() - 0.80) < 1e-4);
    QCOMPARE(fltAfter.value(QStringLiteral("hpfEnabled")).toBool(), true);
    QCOMPARE(ctrl.getCompressorParams().value(QStringLiteral("thresholdDb")).toDouble(), -18.0);

    // 3. Apply Per-DSP Reverb "Hall" while Reverb node is OFF — stays OFF, params updated
    QVERIFY(ctrl.isDspNodeBypassed(QStringLiteral("Reverb")));
    QVERIFY(ctrl.applyPerDspPreset(QStringLiteral("reverb"), QStringLiteral("Hall")));
    QVERIFY(ctrl.isDspNodeBypassed(QStringLiteral("Reverb")));
    const QVariantMap revAfter = ctrl.getReverbParams();
    QCOMPARE(revAfter.value(QStringLiteral("decaySeconds")).toDouble(), 2.5);
    QCOMPARE(revAfter.value(QStringLiteral("predelayMs")).toDouble(), 35.0);
    QCOMPARE(revAfter.value(QStringLiteral("roomSize")).toDouble(), 0.85);

    // 3b. Apply Per-DSP PEQ "Unity" while PEQ node is ON — stays ON, all bands OFF, Preamp 0.0 dB
    QVERIFY(!ctrl.isDspNodeBypassed(QStringLiteral("PEQ")));
    QVERIFY(ctrl.applyPerDspPreset(QStringLiteral("peq"), QStringLiteral("Unity")));
    QVERIFY(!ctrl.isDspNodeBypassed(QStringLiteral("PEQ")));
    QCOMPARE(ctrl.getPeqPreampDb(), 0.0);
    for (int b = 0; b < 16; ++b) {
        QCOMPARE(ctrl.getPeqBand(false, b).value(QStringLiteral("enabled")).toBool(), false);
        QCOMPARE(ctrl.getPeqBand(true, b).value(QStringLiteral("enabled")).toBool(), false);
    }

    // 4. Apply Global "Unity" — all 7 nodes OFF, all defaults restored, Trim/Master/LC/GEQ+PEQ Global Bypass unchanged
    QVERIFY(ctrl.applyGlobalDspPreset(QStringLiteral("Unity")));
    QVERIFY(ctrl.isDspNodeBypassed(QStringLiteral("PEQ")));
    QVERIFY(ctrl.isDspNodeBypassed(QStringLiteral("GEQ")));
    QVERIFY(ctrl.isDspNodeBypassed(QStringLiteral("Compressor")));
    QVERIFY(ctrl.isDspNodeBypassed(QStringLiteral("Limiter")));
    QVERIFY(ctrl.isDspNodeBypassed(QStringLiteral("Reverb")));
    QCOMPARE(ctrl.getFilterParams().value(QStringLiteral("hpfEnabled")).toBool(), false);
    QCOMPARE(ctrl.getFilterParams().value(QStringLiteral("lpfEnabled")).toBool(), false);
    QCOMPARE(ctrl.getDspTrim(QStringLiteral("peq"), false), 2.5);
    QCOMPARE(ctrl.isGeqGlobalBypass(), true);
    QCOMPARE(ctrl.isPeqGlobalBypass(), true);
    QCOMPARE(ctrl.listeningPresetName(), QStringLiteral("Harman Target"));
}

void TestDspPresets::testP3InvalidFilePreservesPriorState() {
    EngineController ctrl;
    QVERIFY(ctrl.initialize(true));
    QVERIFY(ctrl.applyGlobalDspPreset(QStringLiteral("Big Band")));

    const QString brokenPath = m_tempDir->filePath(QStringLiteral("broken_preset.json"));
    {
        QFile f(brokenPath);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("{ \"format\": \"desk32-dsp-preset\", \"version\": 999, \"kind\": \"global\" }");
    }

    QVERIFY(!ctrl.applyDspPresetFromFile(brokenPath));
    QCOMPARE(ctrl.lastDspPresetReport().value(QStringLiteral("ok")).toBool(), false);
    const QString errMsg = ctrl.lastDspPresetReport().value(QStringLiteral("errorMessage")).toString();
    QVERIFY(!errMsg.isEmpty());

    desk32::core::log::LogService::instance().flush();
    desk32::core::log::LogFilter f;
    f.category = "PresetManagement";
    f.status = "Failed";
    f.target = brokenPath.toStdString();
    const auto logs = desk32::core::log::LogService::instance().queryLogs(f);
    QVERIFY(!logs.empty());
    QCOMPARE(QString::fromStdString(logs.front().operation), QStringLiteral("ApplyDspPreset"));
    QCOMPARE(logs.front().errorCode, desk32::core::log::ErrorCode::PresetParseFailed);
    QVERIFY(QString::fromStdString(logs.front().message).contains(errMsg));

    // Prior Big Band state completely preserved
    QCOMPARE(ctrl.activeGlobalPresetName(), QStringLiteral("Big Band"));
    QCOMPARE(ctrl.getCompressorParams().value(QStringLiteral("thresholdDb")).toDouble(), -15.0);
    QVERIFY(!ctrl.isDspNodeBypassed(QStringLiteral("GEQ")));
}

void TestDspPresets::testP3RenderPathReflectsGlobalPreset() {
    EngineController ctrl;
    QVERIFY(ctrl.initialize(true));

    // Apply Orchestra Hall (PEQ + Reverb + Limiter ON) and set Listening Correction to Harman Target
    ctrl.setListeningPreset(QStringLiteral("Harman Target"));
    QVERIFY(ctrl.applyGlobalDspPreset(QStringLiteral("Orchestra Hall")));

    // Verify Render Monitor / Offline Render consistency & 0.0 Listening Correction leakage
    const QVariantMap res = ctrl.verifyRenderTapConsistency();
    QVERIFY2(res.value(QStringLiteral("consistent")).toBool(),
             qPrintable(QString("Render consistency failed: maxAbsDiff=%1 leakage=%2")
                            .arg(res.value(QStringLiteral("maxAbsDiff")).toDouble())
                            .arg(res.value(QStringLiteral("listeningLeakage")).toDouble())));
    QCOMPARE(res.value(QStringLiteral("listeningLeakage")).toDouble(), 0.0);
}

void TestDspPresets::testListeningPresetUserApplyPersistAndIsolation() {
    auto &sm = SettingsManager::instance();
    sm.resetForTesting();
    sm.setConfigFilePathForTesting(m_tempDir->filePath(QStringLiteral("lc_settings.json")));
    QVERIFY(sm.load());

    {
        EngineController ctrl;
        QVERIFY(ctrl.initialize(true));

        // 5. Verify Harman Target has strictly monotonic frequencies and +2.5 dB on band 11 (4000 Hz)
        QVERIFY(ctrl.setListeningPreset(QStringLiteral("Harman Target")));
        double prevL = 0.0;
        double prevR = 0.0;
        for (int i = 0; i < 16; ++i) {
            const double fl = ctrl.getListeningBand(false, i).value(QStringLiteral("frequency")).toDouble();
            const double fr = ctrl.getListeningBand(true, i).value(QStringLiteral("frequency")).toDouble();
            QVERIFY2(fl > prevL, qPrintable(QStringLiteral("Non-monotonic left freq at band %1").arg(i)));
            QVERIFY2(fr > prevR, qPrintable(QStringLiteral("Non-monotonic right freq at band %1").arg(i)));
            prevL = fl;
            prevR = fr;
        }
        QCOMPARE(ctrl.getListeningBand(false, 7).value(QStringLiteral("frequency")).toDouble(), 630.0);
        QCOMPARE(ctrl.getListeningBand(false, 7).value(QStringLiteral("gainDb")).toDouble(), 0.0);
        QCOMPARE(ctrl.getListeningBand(false, 11).value(QStringLiteral("frequency")).toDouble(), 4000.0);
        QCOMPARE(ctrl.getListeningBand(false, 11).value(QStringLiteral("gainDb")).toDouble(), 2.5);

        // 1. Save user LC preset with asymmetric bands & preamp, switch away, then apply via setListeningPreset()
        ctrl.setListeningBand(false, 5, 250.0, -3.5, 1.8, 0, true);
        ctrl.setListeningBand(true, 5, 250.0, 2.5, 1.2, 0, true);
        ctrl.setListeningPreampDb(-2.0);
        QCOMPARE(ctrl.listeningPresetName(), QStringLiteral("Custom"));
        QVERIFY(ctrl.saveListeningPreset(QStringLiteral("UserStudioLC"), false));
        QVERIFY(!ctrl.saveListeningPreset(QStringLiteral("UserStudioLC"), false)); // duplicate without overwrite must fail
        QVERIFY(!ctrl.saveListeningPreset(QStringLiteral("Monitor Flat"), false)); // built-in read-only must fail

        QVERIFY(ctrl.setListeningPreset(QStringLiteral("Monitor Flat")));
        QCOMPARE(ctrl.listeningPresetName(), QStringLiteral("Monitor Flat"));
        QCOMPARE(ctrl.getListeningBand(false, 5).value(QStringLiteral("gainDb")).toDouble(), 0.0);
        QCOMPARE(ctrl.getListeningPreampDb(), 0.0);

        QVERIFY(ctrl.setListeningPreset(QStringLiteral("UserStudioLC")));
        QCOMPARE(ctrl.listeningPresetName(), QStringLiteral("UserStudioLC"));
        QCOMPARE(ctrl.getListeningBand(false, 5).value(QStringLiteral("gainDb")).toDouble(), -3.5);
        QCOMPARE(ctrl.getListeningBand(true, 5).value(QStringLiteral("gainDb")).toDouble(), 2.5);
        QCOMPARE(ctrl.getListeningPreampDb(), -2.0);
        QCOMPARE(sm.listeningPreset(), QStringLiteral("UserStudioLC"));

        // 3. Non-existent preset returns false, keeps prior state, and logs Failed + PresetNotFound
        QVERIFY(!ctrl.setListeningPreset(QStringLiteral("DoesNotExistLC")));
        QCOMPARE(ctrl.listeningPresetName(), QStringLiteral("UserStudioLC"));
        QCOMPARE(ctrl.getListeningBand(false, 5).value(QStringLiteral("gainDb")).toDouble(), -3.5);
        QCOMPARE(ctrl.lastDspPresetReport().value(QStringLiteral("ok")).toBool(), false);
        desk32::core::log::LogService::instance().flush();
        desk32::core::log::LogFilter lf;
        lf.category = "ListeningCorrection";
        lf.status = "Failed";
        lf.target = "DoesNotExistLC";
        const auto failLogs = desk32::core::log::LogService::instance().queryLogs(lf);
        QVERIFY(!failLogs.empty());
        QCOMPARE(failLogs.front().errorCode, desk32::core::log::ErrorCode::PresetNotFound);

        // 4. applyPeqPreset() must NEVER load Listening Correction presets into Mastering PEQ
        ctrl.applyPeqPreset(QStringLiteral("Monitor Flat"));
        QCOMPARE(ctrl.getPeqBand(false, 5).value(QStringLiteral("gainDb")).toDouble(), 0.0);
        ctrl.applyPeqPreset(QStringLiteral("UserStudioLC"));
        QCOMPARE(ctrl.getPeqBand(false, 5).value(QStringLiteral("gainDb")).toDouble(), 0.0);
        ctrl.applyPeqPreset(QStringLiteral("Acoustic Clarity"));
        QCOMPARE(ctrl.getPeqBand(false, 5).value(QStringLiteral("gainDb")).toDouble(), 0.0);
        desk32::core::log::LogService::instance().flush();
        desk32::core::log::LogFilter pf;
        pf.category = "DSP";
        pf.status = "Failed";
        pf.target = "UserStudioLC";
        const auto peqFailLogs = desk32::core::log::LogService::instance().queryLogs(pf);
        QVERIFY(!peqFailLogs.empty());
        QCOMPARE(peqFailLogs.front().errorCode, desk32::core::log::ErrorCode::PresetNotFound);

        // 6. Verify actual audio path amplitude change on Listening Correction preset switch (both 48kHz and 192kHz)
        auto measureToneRmsDb = [&](double freqHz, double rateHz) -> double {
            ctrl.setFixedGraphSampleRate(rateHz);
            const size_t nFrames = static_cast<size_t>(rateHz * 1.5);
            const QString wavPath = m_tempDir->filePath(
                QStringLiteral("lc_tone_%1_%2.wav").arg(static_cast<int>(freqHz)).arg(static_cast<int>(rateHz)));
            {
                QFile f(wavPath);
                if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return -999.0;
                const uint32_t srInt = static_cast<uint32_t>(rateHz);
                const uint32_t dataBytes = static_cast<uint32_t>(nFrames * 2 * sizeof(float));
                const uint32_t riffSize = 36u + dataBytes;
                auto wr32 = [&](uint32_t v) { f.write(reinterpret_cast<const char *>(&v), 4); };
                auto wr16 = [&](uint16_t v) { f.write(reinterpret_cast<const char *>(&v), 2); };
                f.write("RIFF", 4); wr32(riffSize); f.write("WAVE", 4);
                f.write("fmt ", 4); wr32(16); wr16(3); wr16(2); wr32(srInt);
                wr32(srInt * 8); wr16(8); wr16(32);
                f.write("data", 4); wr32(dataBytes);
                std::vector<float> pcm(nFrames * 2);
                for (size_t i = 0; i < nFrames; ++i) {
                    const float s = static_cast<float>(
                        0.25 * std::sin(2.0 * M_PI * freqHz * static_cast<double>(i) / rateHz));
                    pcm[i * 2] = s;
                    pcm[i * 2 + 1] = s;
                }
                f.write(reinterpret_cast<const char *>(pcm.data()), dataBytes);
            }
            auto *deckA = ctrl.deckManager()->deck('A');
            if (!deckA || !ctrl.loadTrack(QStringLiteral("A"), wavPath)) return -999.0;
            ctrl.play(QStringLiteral("A"));
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (deckA->worker().ringBuffer().availableRead() < 16384 &&
                   std::chrono::steady_clock::now() < deadline) {
                QTest::qWait(10);
            }
            if (deckA->worker().ringBuffer().availableRead() < 16384) {
                ctrl.stop(QStringLiteral("A"));
                return -999.0;
            }
            std::vector<float> buf(4096 * 2, 0.0f);
            for (int blk = 0; blk < 6; ++blk) {
                ctrl.renderOfflineBlock(buf.data(), 4096);
            }
            double sumSqL = 0.0;
            const size_t skip = 1024;
            for (size_t i = skip; i < 4096; ++i) {
                const double s = static_cast<double>(buf[i * 2]);
                sumSqL += s * s;
            }
            ctrl.stop(QStringLiteral("A"));
            return 10.0 * std::log10(std::max(1e-24, sumSqL / static_cast<double>(4096 - skip)));
        };
        ctrl.setDirectModeEnabled(false);
        ctrl.setGlobalDspBypass(false);
        ctrl.setOutputRoutingMode(0);
        ctrl.setMasterGain(1.0);
        ctrl.setListeningVolume(1.0);
        QVERIFY(ctrl.setListeningPreset(QStringLiteral("Monitor Flat")));
        const double flat60Db48 = measureToneRmsDb(60.0, 48000.0);
        QVERIFY(ctrl.setListeningPreset(QStringLiteral("Harman Target")));
        const double harman60Db48 = measureToneRmsDb(60.0, 48000.0);
        qInfo("LC 60Hz @48kHz: Flat=%.2f dB, Harman=%.2f dB (delta=+%.2f dB)",
              flat60Db48, harman60Db48, harman60Db48 - flat60Db48);
        QVERIFY2(harman60Db48 - flat60Db48 > 3.0,
                 qPrintable(QString("Expected >+3.0 dB at 60 Hz for Harman Target, got %1 dB (flat=%2)")
                                .arg(harman60Db48 - flat60Db48).arg(flat60Db48)));

        QVERIFY(ctrl.setListeningPreset(QStringLiteral("Monitor Flat")));
        const double flat250Db192 = measureToneRmsDb(250.0, 192000.0);
        QVERIFY(ctrl.setListeningPreset(QStringLiteral("UserStudioLC"))); // -3.5 dB @250Hz + -2.0 dB preamp = -5.5 dB
        const double user250Db192 = measureToneRmsDb(250.0, 192000.0);
        qInfo("LC 250Hz @192kHz: Flat=%.2f dB, UserStudioLC=%.2f dB (delta=%.2f dB)",
              flat250Db192, user250Db192, user250Db192 - flat250Db192);
        QVERIFY2(flat250Db192 - user250Db192 > 4.5,
                 qPrintable(QString("Expected >4.5 dB attenuation for UserStudioLC @192kHz, got %1 dB (flat=%2)")
                                .arg(flat250Db192 - user250Db192).arg(flat250Db192)));

        // Verify getListeningCurve includes preampDb offset cleanly
        QVERIFY(ctrl.setListeningPreset(QStringLiteral("Monitor Flat")));
        ctrl.setListeningPreampDb(-2.5);
        const QVariantList preampCurve = ctrl.getListeningCurve(false, 64);
        QCOMPARE(preampCurve.size(), 64);
        const double preampLowDb = preampCurve.first().toMap().value(QStringLiteral("db")).toDouble();
        QVERIFY2(std::abs(preampLowDb - (-2.5)) < 1e-6,
                 qPrintable(QString("Expected getListeningCurve preamp offset -2.5 dB, got %1").arg(preampLowDb)));

        // Verify UI curve sample rate follows fixed graph sample rate changes (18 kHz peaking near 48 kHz Nyquist vs 192 kHz)
        QVERIFY(ctrl.setListeningPreset(QStringLiteral("Monitor Flat")));
        ctrl.setListeningBand(false, 15, 18000.0, 6.0, 2.0, 0, true); // Peak at 18 kHz
        ctrl.setFixedGraphSampleRate(48000.0);
        const double peak18kAt48k = ctrl.getListeningCurve(false, 64).last().toMap().value(QStringLiteral("db")).toDouble();
        ctrl.setFixedGraphSampleRate(192000.0);
        const double peak18kAt192k = ctrl.getListeningCurve(false, 64).last().toMap().value(QStringLiteral("db")).toDouble();
        QVERIFY2(peak18kAt192k > peak18kAt48k + 1.0,
                 qPrintable(QString("Expected UI Listening curve at 20 kHz to reflect 192 kHz sample rate (48k=%1, 192k=%2)")
                                .arg(peak18kAt48k).arg(peak18kAt192k)));

        QVERIFY(ctrl.setListeningPreset(QStringLiteral("UserStudioLC")));
    }

    // 2. Startup restore (new EngineController reading SettingsManager) restores user LC preset
    {
        EngineController restoredCtrl;
        QVERIFY(restoredCtrl.initialize(true));
        QCOMPARE(restoredCtrl.listeningPresetName(), QStringLiteral("UserStudioLC"));
        QCOMPARE(restoredCtrl.getListeningBand(false, 5).value(QStringLiteral("gainDb")).toDouble(), -3.5);
        QCOMPARE(restoredCtrl.getListeningBand(true, 5).value(QStringLiteral("gainDb")).toDouble(), 2.5);
        QCOMPARE(restoredCtrl.getListeningPreampDb(), -2.0);
    }

    QVERIFY(PresetManager::instance().deletePreset(
        QString::fromLatin1(PresetCategories::ListeningCorrection), QStringLiteral("UserStudioLC")));
    sm.resetForTesting();
}

QTEST_MAIN(TestDspPresets)
#include "test_dsp_presets.moc"
