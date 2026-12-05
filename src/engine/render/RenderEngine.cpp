#include "RenderEngine.hpp"
#include "core/log/LogErrorCodes.hpp"
#include "engine/decoder/FFmpegAudioDecoder.hpp"
#include "engine/dsp/Resampler.hpp"
#include "engine/workspace/WorkspaceManager.hpp"
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStorageInfo>
#include <QDateTime>
#include <QThread>
#include <QDebug>
#include <QSet>
#include <sys/stat.h>
#include <array>
#include <algorithm>
#include <chrono>

namespace desk32::engine::render {

RenderEngine& RenderEngine::instance() {
    static RenderEngine s_instance;
    return s_instance;
}

RenderEngine::RenderEngine(QObject* parent)
    : QObject(parent)
{
    // Start background render worker thread
    m_workerThread = std::thread(&RenderEngine::workerLoop, this);
}

RenderEngine::~RenderEngine() {
    stop();
}

void RenderEngine::stop() {
    clearTestTaskHook();
    clearTestConvertHook();
    cancelAllRenders();
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_stopWorker.store(true, std::memory_order_release);
    }
    m_queueCv.notify_all();
    if (m_workerThread.joinable()) {
        m_workerThread.join();
    }
}

bool RenderEngine::stopWithTimeout(uint32_t timeoutMs) {
    clearTestTaskHook();
    clearTestConvertHook();
    cancelAllRenders();
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_stopWorker.store(true, std::memory_order_release);
    }
    m_queueCv.notify_all();
    bool exited = false;
    {
        std::unique_lock<std::mutex> lock(m_exitMutex);
        exited = m_exitCv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                                   [this]() { return m_workerExited; });
    }
    if (exited) {
        if (m_workerThread.joinable()) {
            m_workerThread.join();
        }
        return true;
    }
    if (m_workerThread.joinable()) {
        m_workerThread.detach();
    }
    return false;
}

void RenderEngine::restartForTesting() {
    if (m_workerThread.joinable()) {
        stop();
    }
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        while (!m_taskQueue.empty()) {
            m_taskQueue.pop();
        }
        m_currentTask = RenderTaskInfo{};
        m_stopWorker.store(false, std::memory_order_release);
        m_cancelRequested.store(false, std::memory_order_release);
        m_cancelAllRequested.store(false, std::memory_order_release);
        m_isRendering.store(false, std::memory_order_release);
        m_workerState.store(RenderWorkerState::Idle, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> lock(m_exitMutex);
        m_workerExited = false;
    }
    m_workerThread = std::thread(&RenderEngine::workerLoop, this);
}

RenderWorkerState RenderEngine::workerState() const noexcept {
    std::lock_guard<std::mutex> lock(m_queueMutex);
    return m_workerState.load(std::memory_order_acquire);
}

bool RenderEngine::isIdle() const noexcept {
    std::lock_guard<std::mutex> lock(m_queueMutex);
    return m_taskQueue.empty() &&
           m_workerState.load(std::memory_order_acquire) == RenderWorkerState::Idle &&
           !m_isRendering.load(std::memory_order_acquire);
}

bool RenderEngine::isRendering() const noexcept {
    std::lock_guard<std::mutex> lock(m_queueMutex);
    const RenderWorkerState state = m_workerState.load(std::memory_order_acquire);
    return m_isRendering.load(std::memory_order_acquire) ||
           state == RenderWorkerState::Starting ||
           state == RenderWorkerState::Rendering;
}

int RenderEngine::queuedTasksCount() const noexcept {
    std::lock_guard<std::mutex> lock(m_queueMutex);
    return static_cast<int>(m_taskQueue.size());
}

RenderTaskInfo RenderEngine::currentTaskInfo() const {
    std::lock_guard<std::mutex> lock(m_queueMutex);
    if (m_currentTask.taskId.isEmpty() && !m_taskQueue.empty()) {
        return m_taskQueue.front();
    }
    return m_currentTask;
}

void RenderEngine::cancelCurrentRender() {
    std::lock_guard<std::mutex> lock(m_queueMutex);
    const RenderWorkerState state = m_workerState.load(std::memory_order_acquire);
    if (m_isRendering.load(std::memory_order_acquire) ||
        state == RenderWorkerState::Starting ||
        state == RenderWorkerState::Rendering ||
        !m_taskQueue.empty()) {
        m_cancelRequested.store(true, std::memory_order_release);
    }
}

void RenderEngine::cancelAllRenders() {
    std::lock_guard<std::mutex> lock(m_queueMutex);
    const RenderWorkerState state = m_workerState.load(std::memory_order_acquire);
    if (m_isRendering.load(std::memory_order_acquire) ||
        state == RenderWorkerState::Starting ||
        state == RenderWorkerState::Rendering ||
        !m_taskQueue.empty()) {
        m_cancelRequested.store(true, std::memory_order_release);
        m_cancelAllRequested.store(true, std::memory_order_release);
    }
}

void RenderEngine::setTestTaskHook(TestTaskHook hook, TestHookCleanupCallback cleanupCb) {
    TestHookCleanupCallback prevCleanup;
    {
        std::lock_guard<std::mutex> lock(m_testHookMutex);
        prevCleanup = std::move(m_testHookCleanupCb);
        if (hook) {
            m_testTaskHook = std::make_shared<TestTaskHook>(std::move(hook));
        } else {
            m_testTaskHook.reset();
        }
        m_testHookCleanupCb = std::move(cleanupCb);
    }
    if (prevCleanup) {
        prevCleanup();
    }
}

void RenderEngine::clearTestTaskHook() {
    TestHookCleanupCallback cleanupCb;
    {
        std::lock_guard<std::mutex> lock(m_testHookMutex);
        m_testTaskHook.reset();
        cleanupCb = std::move(m_testHookCleanupCb);
    }
    if (cleanupCb) {
        cleanupCb();
    }
}

std::shared_ptr<RenderEngine::TestTaskHook> RenderEngine::getTestTaskHook() const {
    std::lock_guard<std::mutex> lock(m_testHookMutex);
    return m_testTaskHook;
}

void RenderEngine::setTestConvertHook(TestConvertHook hook) {
    std::lock_guard<std::mutex> lock(m_testHookMutex);
    if (hook) {
        m_testConvertHook = std::make_shared<TestConvertHook>(std::move(hook));
    } else {
        m_testConvertHook.reset();
    }
}

void RenderEngine::clearTestConvertHook() {
    std::lock_guard<std::mutex> lock(m_testHookMutex);
    m_testConvertHook.reset();
}

std::shared_ptr<RenderEngine::TestConvertHook> RenderEngine::getTestConvertHook() const {
    std::lock_guard<std::mutex> lock(m_testHookMutex);
    return m_testConvertHook;
}

void RenderEngine::setDatabasePath(const QString& dbPath) {
    std::lock_guard<std::mutex> lock(m_queueMutex);
    m_dbPath = dbPath;
}

QString RenderEngine::databasePath() const {
    std::lock_guard<std::mutex> lock(m_queueMutex);
    return m_dbPath;
}

void RenderEngine::setWorkspacePath(const QString& workspacePath) {
    std::lock_guard<std::mutex> lock(m_queueMutex);
    m_workspacePath = workspacePath.trimmed().isEmpty() ? QString() : QDir::cleanPath(workspacePath);
}

QString RenderEngine::workspacePath() const {
    std::lock_guard<std::mutex> lock(m_queueMutex);
    return m_workspacePath;
}

RenderDspSnapshot RenderEngine::captureTemplateSnapshot() const {
    std::lock_guard<std::mutex> lock(m_templateMutex);
    return m_templateChain.createSnapshot();
}

namespace {

QJsonObject buildPeqDigestFromBands(
    bool effectiveEnabled,
    double preampDb,
    const std::array<ParametricEQ::BandConfig, ParametricEQ::BANDS_PER_CHANNEL>& leftBands,
    const std::array<ParametricEQ::BandConfig, ParametricEQ::BANDS_PER_CHANNEL>& rightBands)
{
    auto round4 = [](double v) -> double {
        return std::round(v * 10000.0) / 10000.0;
    };

    int enabledL = 0, enabledR = 0;
    int nonzeroL = 0, nonzeroR = 0;
    double gainSumL = 0.0, gainSumR = 0.0;
    double absGainSumL = 0.0, absGainSumR = 0.0;

    for (size_t i = 0; i < ParametricEQ::BANDS_PER_CHANNEL; ++i) {
        const auto& lb = leftBands[i];
        if (lb.enabled) {
            ++enabledL;
            gainSumL += lb.gainDb;
            absGainSumL += std::abs(lb.gainDb);
            if (std::abs(lb.gainDb) > 1e-6) {
                ++nonzeroL;
            }
        }

        const auto& rb = rightBands[i];
        if (rb.enabled) {
            ++enabledR;
            gainSumR += rb.gainDb;
            absGainSumR += std::abs(rb.gainDb);
            if (std::abs(rb.gainDb) > 1e-6) {
                ++nonzeroR;
            }
        }
    }

    QJsonObject out;
    out.insert(QStringLiteral("enabled"), effectiveEnabled);
    out.insert(QStringLiteral("preamp_db"), round4(preampDb));
    out.insert(QStringLiteral("enabled_bands_l"), enabledL);
    out.insert(QStringLiteral("enabled_bands_r"), enabledR);
    out.insert(QStringLiteral("nonzero_bands_l"), nonzeroL);
    out.insert(QStringLiteral("nonzero_bands_r"), nonzeroR);
    out.insert(QStringLiteral("gain_sum_l"), round4(gainSumL));
    out.insert(QStringLiteral("gain_sum_r"), round4(gainSumR));
    out.insert(QStringLiteral("abs_gain_sum_l"), round4(absGainSumL));
    out.insert(QStringLiteral("abs_gain_sum_r"), round4(absGainSumR));
    return out;
}

} // namespace

QJsonObject RenderEngine::buildPeqDigest(const RenderDspSnapshot& snap) {
    return buildPeqDigestFromBands(snap.peqEnabled, snap.peqPreampDb, snap.peqLeftBands, snap.peqRightBands);
}

QJsonObject RenderEngine::buildPeqDigest(const ParametricEQ& peq, bool effectiveEnabled) {
    std::array<ParametricEQ::BandConfig, ParametricEQ::BANDS_PER_CHANNEL> lb{}, rb{};
    for (size_t i = 0; i < ParametricEQ::BANDS_PER_CHANNEL; ++i) {
        lb[i] = peq.leftBand(i);
        rb[i] = peq.rightBand(i);
    }
    return buildPeqDigestFromBands(effectiveEnabled, peq.preampDb(), lb, rb);
}

bool RenderEngine::validatePreflight(const QString& sourceFolder, qint64 requiredBytes, QString& outError) {
    QFileInfo dirInfo(sourceFolder);
    if (!dirInfo.exists() || !dirInfo.isDir()) {
        outError = QString("Source folder does not exist: %1").arg(sourceFolder);
        return false;
    }

    if (!dirInfo.isWritable()) {
        outError = QString("Write permission denied for target directory: %1. Desk32 does not request or escalate privileges.")
                       .arg(sourceFolder);
        return false;
    }

    QStorageInfo storage(sourceFolder);
    if (storage.isValid()) {
        // Enforce required space plus a 20MB safety margin
        if (storage.bytesAvailable() < (requiredBytes + 20 * 1024 * 1024)) {
            outError = QString("Insufficient disk space in %1: %2 MB available, %3 MB required.")
                           .arg(sourceFolder)
                           .arg(storage.bytesAvailable() / (1024 * 1024))
                           .arg((requiredBytes + 20 * 1024 * 1024) / (1024 * 1024));
            return false;
        }
    }

    return true;
}

bool RenderEngine::validateOutputContainment(const RenderTaskInfo& task,
                                            QString& outError,
                                            StatDevResolver statDevFn) {
    const bool usingWorkspace = !task.workspaceFolder.isEmpty();
    const QString targetRoot = usingWorkspace ? task.workspaceFolder : task.sourceFolder;

    if (targetRoot.isEmpty() || task.finalOutputDir.isEmpty()) {
        outError = "Target output root or output directory path is empty.";
        return false;
    }

    QFileInfo srcFolderInfo(targetRoot);
    if (!srcFolderInfo.exists() || !srcFolderInfo.isDir()) {
        outError = QString("%1 does not exist or is not a directory: %2")
                       .arg(usingWorkspace ? QStringLiteral("Workspace folder") : QStringLiteral("Source folder"),
                            targetRoot);
        return false;
    }

    // 1. Resolve canonical target root directory
    QString canonicalSource = srcFolderInfo.canonicalFilePath();
    if (canonicalSource.isEmpty()) {
        outError = QString("Failed to resolve canonical path for target folder: %1").arg(targetRoot);
        return false;
    }

    // 2. Output directory parent must be strictly contained inside canonical target root
    QFileInfo outDirInfo(task.finalOutputDir);
    QDir parentDir = outDirInfo.dir();
    QString canonicalParent = parentDir.canonicalPath();
    if (canonicalParent.isEmpty()) {
        outError = QString("Failed to resolve parent directory for output path: %1").arg(task.finalOutputDir);
        return false;
    }

    // Output must be an immediate child of the target folder (prevent directory traversal or external paths)
    if (QDir::cleanPath(canonicalParent) != QDir::cleanPath(canonicalSource)) {
        outError = usingWorkspace
            ? QString("Render output directory '%1' escapes workspace directory '%2'.")
                  .arg(task.finalOutputDir, targetRoot)
            : QString("Render output directory '%1' escapes original sound source directory '%2'.")
                  .arg(task.finalOutputDir, task.sourceFolder);
        return false;
    }

    // 3. Output directory cannot point to source file itself or any track file or internal .desk32 directory
    if (outDirInfo.fileName().startsWith(QStringLiteral(".desk32"))) {
        outError = QString("Output directory conflicts with reserved internal metadata prefix: %1")
                       .arg(outDirInfo.fileName());
        return false;
    }
    if (!task.sourcePath.isEmpty()) {
        QFileInfo srcFileInfo(task.sourcePath);
        if (QDir::cleanPath(outDirInfo.absoluteFilePath()) == QDir::cleanPath(srcFileInfo.absoluteFilePath())) {
            outError = "Output directory conflicts with original sound source file.";
            return false;
        }
    }
    for (const auto& tf : task.trackFiles) {
        if (outDirInfo.fileName() == tf) {
            outError = QString("Output directory name matches original sound source file: %1").arg(tf);
            return false;
        }
    }

    // 4. Output directory must not be a symlink
    if (outDirInfo.isSymLink() || QFileInfo(outDirInfo.dir().absolutePath()).isSymLink()) {
        outError = QString("Output directory cannot be a symbolic link: %1").arg(task.finalOutputDir);
        return false;
    }

    // 5. Staging directory must also be directly inside canonical target folder
    if (!task.stagingDir.isEmpty()) {
        QFileInfo stagingInfo(task.stagingDir);
        QDir stagingParent = stagingInfo.dir();
        QString canonicalStagingParent = stagingParent.canonicalPath();
        if (QDir::cleanPath(canonicalStagingParent) != QDir::cleanPath(canonicalSource)) {
            outError = usingWorkspace
                ? QString("Staging directory '%1' escapes workspace directory '%2'.")
                      .arg(task.stagingDir, targetRoot)
                : QString("Staging directory '%1' escapes original sound source directory '%2'.")
                      .arg(task.stagingDir, task.sourceFolder);
            return false;
        }
        if (stagingInfo.isSymLink() || QFileInfo(stagingInfo.dir().absolutePath()).isSymLink()) {
            outError = QString("Staging directory cannot be a symbolic link: %1").arg(task.stagingDir);
            return false;
        }
    }

    // 6. Verify same filesystem (stat st_dev match between source folder and output parent)
    dev_t sourceDev = 0;
    dev_t parentDev = 0;

    if (statDevFn) {
        if (!statDevFn(canonicalSource, sourceDev)) {
            outError = QString("Failed to resolve device for source directory: %1").arg(canonicalSource);
            return false;
        }
        if (!statDevFn(canonicalParent, parentDev)) {
            outError = QString("Failed to resolve device for output parent directory: %1").arg(canonicalParent);
            return false;
        }
    } else {
        struct stat stSource{}, stParent{};
        if (stat(canonicalSource.toLocal8Bit().constData(), &stSource) != 0) {
            outError = QString("Failed to stat source directory: %1").arg(canonicalSource);
            return false;
        }
        if (stat(canonicalParent.toLocal8Bit().constData(), &stParent) != 0) {
            outError = QString("Failed to stat output parent directory: %1").arg(canonicalParent);
            return false;
        }
        sourceDev = stSource.st_dev;
        parentDev = stParent.st_dev;
    }

    if (sourceDev != parentDev) {
        outError = QString("Staging and output directories must reside on the same filesystem as source: "
                           "source dev=%1, parent dev=%2").arg(sourceDev).arg(parentDev);
        return false;
    }

    return true;
}

QString RenderEngine::enqueueTrackRender(const QString& trackPath, const RenderSettings& settings) {
    QFileInfo fi(trackPath);
    if (!fi.exists() || !fi.isFile() || fi.isSymLink() || fi.fileName().startsWith(QStringLiteral(".desk32"))) {
        qWarning() << "RenderEngine: track file invalid or excluded:" << trackPath;
        return QString();
    }

    RenderTaskInfo task;
    task.taskId = QString("track_%1_%2")
                      .arg(QDateTime::currentMSecsSinceEpoch())
                      .arg(m_nextTaskSeq.fetch_add(1, std::memory_order_relaxed));
    task.type = RenderType::SingleTrack;
    task.sourcePath = trackPath;
    task.sourceFolder = fi.absolutePath();
    task.trackFiles.append(fi.fileName());
    task.totalTracks = 1;
    task.settings = settings;
    task.dspSnapshot = captureTemplateSnapshot(); // P0-03: Freeze immutable DSP snapshot at enqueue time
    task.status = RenderStatus::Queued;
    {
        QVariantMap tr;
        tr["trackIndex"] = 1;
        tr["fileName"] = fi.fileName();
        tr["status"] = QStringLiteral("Queued");
        tr["outputFilePath"] = QString();
        tr["errorMessage"] = QString();
        task.trackResults.append(tr);
    }

    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        task.workspaceFolder = m_workspacePath;
        if (m_currentTask.taskId.isEmpty() &&
            m_workerState.load(std::memory_order_acquire) == RenderWorkerState::Idle &&
            !m_isRendering.load(std::memory_order_relaxed)) {
            m_currentTask = task;
        }
        m_taskQueue.push(task);
    }
    m_queueCv.notify_one();
    return task.taskId;
}

QString RenderEngine::enqueueTrackRenderForTesting(const QString& trackPath, const RenderSettings& settings, const QString& testOutputDir) {
    QFileInfo fi(trackPath);
    if (!fi.exists() || !fi.isFile()) {
        qWarning() << "RenderEngine: test track file does not exist:" << trackPath;
        return QString();
    }

    RenderTaskInfo task;
    task.taskId = QString("test_track_%1_%2")
                      .arg(QDateTime::currentMSecsSinceEpoch())
                      .arg(m_nextTaskSeq.fetch_add(1, std::memory_order_relaxed));
    task.type = RenderType::SingleTrack;
    task.sourcePath = trackPath;
    task.sourceFolder = fi.absolutePath();
    task.trackFiles.append(fi.fileName());
    task.totalTracks = 1;
    task.settings = settings;
    task.dspSnapshot = captureTemplateSnapshot();
    task.status = RenderStatus::Queued;
    task.finalOutputDir = testOutputDir;
    {
        QVariantMap tr;
        tr["trackIndex"] = 1;
        tr["fileName"] = fi.fileName();
        tr["status"] = QStringLiteral("Queued");
        tr["outputFilePath"] = QString();
        tr["errorMessage"] = QString();
        task.trackResults.append(tr);
    }

    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        task.workspaceFolder = m_workspacePath;
        if (m_currentTask.taskId.isEmpty() &&
            m_workerState.load(std::memory_order_acquire) == RenderWorkerState::Idle &&
            !m_isRendering.load(std::memory_order_relaxed)) {
            m_currentTask = task;
        }
        m_taskQueue.push(task);
    }
    m_queueCv.notify_one();
    return task.taskId;
}

QJsonArray RenderEngine::buildExcludedUnsupportedJson(const QStringList& excludedFiles) {
    QJsonArray arr;
    for (const QString& fn : excludedFiles) {
        QJsonObject item;
        item.insert(QStringLiteral("file_name"), fn);
        item.insert(QStringLiteral("extension"), QFileInfo(fn).suffix().toLower());
        arr.append(item);
    }
    return arr;
}

namespace {
void appendAlbumExclusionDetails(QJsonObject& det, const RenderTaskInfo& task,
                                 const QJsonArray& excludedJsonArr) {
    if (task.type != RenderType::Album) {
        return;
    }
    det.insert(QStringLiteral("excluded_unsupported_count"),
               task.excludedUnsupportedFiles.size());
    if (!excludedJsonArr.isEmpty()) {
        det.insert(QStringLiteral("excluded_unsupported_files"), excludedJsonArr);
    }
}

struct InputIntegrityPolicy {
    QString codecName;
    QString codecClass;
    uint64_t toleranceFrames = 8ULL;
};

InputIntegrityPolicy classifyInputCodecTolerance(const std::string& rawCodecName, double sampleRate) {
    InputIntegrityPolicy policy;
    const QString codecLower = QString::fromStdString(rawCodecName).trimmed().toLower();
    policy.codecName = codecLower.isEmpty() ? QStringLiteral("unknown") : codecLower;

    const double effectiveRate = (sampleRate > 0.0) ? sampleRate : 48000.0;
    const uint64_t lossyTolerance =
        static_cast<uint64_t>(std::max<int64_t>(0, std::llround(effectiveRate * 0.1)));

    if (codecLower == QStringLiteral("flac") ||
        codecLower == QStringLiteral("alac") ||
        codecLower == QStringLiteral("wavpack") ||
        codecLower.startsWith(QStringLiteral("pcm_"))) {
        policy.codecClass = QStringLiteral("lossless");
        policy.toleranceFrames = 8ULL;
    } else if (codecLower == QStringLiteral("mp3") ||
               codecLower == QStringLiteral("mp3float") ||
               codecLower == QStringLiteral("mp3adu") ||
               codecLower == QStringLiteral("mp3adufloat") ||
               codecLower == QStringLiteral("mp3on4") ||
               codecLower == QStringLiteral("mp3on4float") ||
               codecLower == QStringLiteral("vorbis") ||
               codecLower == QStringLiteral("libvorbis") ||
               codecLower == QStringLiteral("opus") ||
               codecLower == QStringLiteral("libopus")) {
        policy.codecClass = QStringLiteral("lossy");
        policy.toleranceFrames = lossyTolerance;
    } else {
        policy.codecClass = QStringLiteral("unknown_strict");
        policy.toleranceFrames = 8ULL;
    }
    return policy;
}

void appendInputIntegrityDetails(QJsonObject& det, const RenderTrackExecStats& stats) {
    det.insert(QStringLiteral("expected_frames"),
               stats.expectedFrames > 0
                   ? QJsonValue(static_cast<qint64>(stats.expectedFrames))
                   : QJsonValue(QJsonValue::Null));
    det.insert(QStringLiteral("decoded_frames"),
               static_cast<qint64>(stats.inputDecodedFrames));
    det.insert(QStringLiteral("shortfall_frames"),
               stats.expectedFrames > 0
                   ? QJsonValue(static_cast<qint64>(stats.shortfallFrames))
                   : QJsonValue(QJsonValue::Null));
    det.insert(QStringLiteral("tolerance_frames"),
               static_cast<qint64>(stats.toleranceFrames));
    det.insert(QStringLiteral("codec_name"), stats.codecName);
    det.insert(QStringLiteral("codec_class"), stats.codecClass);
}
} // namespace

QString RenderEngine::enqueueAlbumRender(const QString& folderPath, const RenderSettings& settings,
                                         QStringList* outExcludedUnsupported) {
    if (outExcludedUnsupported) {
        outExcludedUnsupported->clear();
    }
    QFileInfo folderInfo(folderPath);
    QDir dir(folderPath);
    if (!dir.exists() || folderInfo.isSymLink() || folderInfo.fileName().startsWith(QStringLiteral(".desk32"))) {
        qWarning() << "RenderEngine: album folder invalid or excluded:" << folderPath;
        return QString();
    }

    // Filter using FolderSession::isSupportedAudioExtension() so .wav/.flac/.mp3/.ogg/.opus/.m4a/.aif/.aiff/.wv
    // and case-insensitive extensions match live session folder scanning (§20.1 / §5.11.6)
    const QFileInfoList list = dir.entryInfoList(QDir::Files | QDir::NoSymLinks, QDir::Unsorted);

    std::vector<std::string> fileNames;
    std::vector<std::string> excludedNames;
    fileNames.reserve(static_cast<size_t>(list.size()));
    for (const auto& fi : list) {
        if (fi.isSymLink() || fi.fileName().startsWith(QStringLiteral(".desk32"))) {
            continue;
        }
        const QString extLower = fi.suffix().toLower();
        if (session::FolderSession::isSupportedAudioExtension(extLower)) {
            fileNames.push_back(fi.fileName().toStdString());
        } else if (session::FolderSession::isKnownUnsupportedAudioExtension(extLower)) {
            excludedNames.push_back(fi.fileName().toStdString());
        }
    }

    auto naturalSortNames = [](std::vector<std::string>& names) {
        std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) {
            return session::NaturalSortComparator::naturalSortLess(a, b);
        });
    };
    naturalSortNames(excludedNames);

    QStringList excludedList;
    excludedList.reserve(static_cast<int>(excludedNames.size()));
    for (const auto& name : excludedNames) {
        excludedList.append(QString::fromStdString(name));
    }
    if (outExcludedUnsupported) {
        *outExcludedUnsupported = excludedList;
    }
    const QJsonArray excludedJsonArr = buildExcludedUnsupportedJson(excludedList);

    QString exclusionSummary;
    if (!excludedList.isEmpty()) {
        constexpr int kMaxPreviewNames = 5;
        const int totalExcl = static_cast<int>(excludedList.size());
        QStringList preview = excludedList.mid(0, std::min(totalExcl, kMaxPreviewNames));
        QString fileListStr = preview.join(QStringLiteral(", "));
        if (totalExcl > kMaxPreviewNames) {
            fileListStr += tr(" (+%1 more)").arg(totalExcl - kMaxPreviewNames);
        }
        exclusionSummary =
            tr("Excluded %1 unsupported audio file(s) from album render: %2.")
                .arg(totalExcl)
                .arg(fileListStr);
    }

    if (fileNames.empty()) {
        const QString folderName = folderInfo.fileName().isEmpty() ? dir.dirName() : folderInfo.fileName();
        if (!excludedList.isEmpty()) {
            QJsonObject exclDet;
            exclDet.insert(QStringLiteral("folder_path"), dir.absolutePath());
            exclDet.insert(QStringLiteral("excluded_count"), excludedList.size());
            exclDet.insert(QStringLiteral("excluded_files"), excludedJsonArr);
            exclDet.insert(QStringLiteral("reason"), QStringLiteral("unsupported_format"));
            core::log::LogService::instance().log(
                "Render", "AlbumEnumerationExcluded", "Warning",
                QString("Excluded %1 unsupported audio file(s) during album render enumeration (%2): %3")
                    .arg(excludedList.size())
                    .arg(dir.absolutePath(), excludedList.join(QStringLiteral(", "))),
                "Folder", dir.absolutePath(),
                QString::fromUtf8(QJsonDocument(exclDet).toJson(QJsonDocument::Compact)),
                QString(), QString(),
                core::log::ErrorCode::RenderAlbumEnumerationExcluded, 0.0);
        }

        const QString errMsg = !excludedList.isEmpty()
            ? tr("Cannot start album render: no renderable audio files found in '%1'. %2 file(s) were excluded (unsupported format) (Error %3).")
                  .arg(folderName)
                  .arg(excludedList.size())
                  .arg(core::log::ErrorCode::RenderAlbumNoSupportedAudioFiles)
            : tr("Cannot start album render: no renderable audio files found in '%1' (Error %2).")
                  .arg(folderName)
                  .arg(core::log::ErrorCode::RenderAlbumNoSupportedAudioFiles);

        QJsonObject failDet;
        failDet.insert(QStringLiteral("folder_path"), dir.absolutePath());
        failDet.insert(QStringLiteral("stage"), QStringLiteral("enumeration"));
        failDet.insert(QStringLiteral("reason"), QStringLiteral("no_supported_audio_files"));
        failDet.insert(QStringLiteral("excluded_unsupported_count"), excludedList.size());
        failDet.insert(QStringLiteral("excluded_unsupported_files"), excludedJsonArr);
        core::log::LogService::instance().log(
            "Render", "QueueAlbumRender", "Failed", errMsg,
            "Folder", dir.absolutePath(),
            QString::fromUtf8(QJsonDocument(failDet).toJson(QJsonDocument::Compact)),
            QString(), QString(),
            core::log::ErrorCode::RenderAlbumNoSupportedAudioFiles, 0.0);

        const QString failTaskId =
            QString("album_fail_%1_%2")
                .arg(QDateTime::currentMSecsSinceEpoch())
                .arg(m_nextTaskSeq.fetch_add(1, std::memory_order_relaxed));
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            if (m_workerState.load(std::memory_order_acquire) == RenderWorkerState::Idle &&
                !m_isRendering.load(std::memory_order_relaxed) &&
                m_taskQueue.empty()) {
                RenderTaskInfo failedInfo;
                failedInfo.taskId = failTaskId;
                failedInfo.type = RenderType::Album;
                failedInfo.sourcePath = folderPath;
                failedInfo.sourceFolder = dir.absolutePath();
                failedInfo.status = RenderStatus::Failed;
                failedInfo.errorMessage = errMsg;
                failedInfo.warningMessage = exclusionSummary;
                failedInfo.excludedUnsupportedFiles = excludedList;
                m_currentTask = failedInfo;
            }
        }
        emit renderTaskFinished(failTaskId, static_cast<int>(RenderStatus::Failed), QString(), errMsg);
        qWarning() << "RenderEngine: no supported audio files in album folder:" << folderPath;
        return QString();
    }

    // Sort deterministically using NaturalSortComparator (Section 2.5)
    naturalSortNames(fileNames);

    QStringList sortedList;
    for (const auto& name : fileNames) {
        sortedList.append(QString::fromStdString(name));
    }

    RenderTaskInfo task;
    task.taskId = QString("album_%1_%2")
                      .arg(QDateTime::currentMSecsSinceEpoch())
                      .arg(m_nextTaskSeq.fetch_add(1, std::memory_order_relaxed));
    task.type = RenderType::Album;
    task.sourcePath = folderPath;
    task.sourceFolder = dir.absolutePath();
    task.trackFiles = sortedList;
    task.totalTracks = static_cast<int>(sortedList.size());
    task.excludedUnsupportedFiles = excludedList;
    task.warningMessage = exclusionSummary;
    task.settings = settings;
    task.dspSnapshot = captureTemplateSnapshot(); // P0-03: Freeze immutable DSP snapshot at enqueue time
    task.status = RenderStatus::Queued;
    for (int idx = 0; idx < sortedList.size(); ++idx) {
        QVariantMap tr;
        tr["trackIndex"] = idx + 1;
        tr["fileName"] = sortedList[idx];
        tr["status"] = QStringLiteral("Queued");
        tr["outputFilePath"] = QString();
        tr["errorMessage"] = QString();
        task.trackResults.append(tr);
    }

    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        task.workspaceFolder = m_workspacePath;
        if (m_currentTask.taskId.isEmpty() &&
            m_workerState.load(std::memory_order_acquire) == RenderWorkerState::Idle &&
            !m_isRendering.load(std::memory_order_relaxed)) {
            m_currentTask = task;
        }
        m_taskQueue.push(task);
    }
    m_queueCv.notify_one();
    return task.taskId;
}

void RenderEngine::resetTaskInfo() {
    std::lock_guard<std::mutex> lock(m_queueMutex);
    m_currentTask = RenderTaskInfo();
    if (m_taskQueue.empty() &&
        m_workerState.load(std::memory_order_acquire) == RenderWorkerState::Idle) {
        m_cancelRequested.store(false, std::memory_order_release);
        m_cancelAllRequested.store(false, std::memory_order_release);
    }
}

void RenderEngine::workerLoop() {
    // P0-02: SQLite Connection is created, owned, and closed strictly within this worker thread
    const QString workerConnName = QString("Desk32RenderWorkerConn_%1")
                                       .arg(reinterpret_cast<quintptr>(QThread::currentThreadId()));
    RenderSequenceManager workerSeqMgr(workerConnName);

    while (!m_stopWorker.load(std::memory_order_acquire)) {
        RenderTaskInfo task;
        QString activeDbPath;
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            if (m_taskQueue.empty()) {
                m_cancelRequested.store(false, std::memory_order_release);
                m_cancelAllRequested.store(false, std::memory_order_release);
                m_isRendering.store(false, std::memory_order_release);
                if (!m_stopWorker.load(std::memory_order_acquire)) {
                    m_workerState.store(RenderWorkerState::Idle, std::memory_order_release);
                }
            }
            m_queueCv.wait(lock, [this]() {
                return m_stopWorker.load(std::memory_order_acquire) || !m_taskQueue.empty();
            });

            if (m_stopWorker.load(std::memory_order_acquire)) {
                m_isRendering.store(false, std::memory_order_release);
                m_workerState.store(RenderWorkerState::Stopping, std::memory_order_release);
                break;
            }

            task = m_taskQueue.front();
            m_taskQueue.pop();
            task.status = RenderStatus::Processing;
            m_currentTask = task;
            activeDbPath = m_dbPath;

            // P0 (Section 3): Atomically transition out of Idle while still holding m_queueMutex
            // so there is zero window where m_taskQueue is empty and the engine appears Idle.
            m_workerState.store(RenderWorkerState::Starting, std::memory_order_release);
            m_isRendering.store(true, std::memory_order_release);
        }

        if (auto hook = getTestTaskHook()) {
            (*hook)(task.taskId, RenderWorkerState::Starting, m_cancelRequested);
        }

        if (!workerSeqMgr.isInitialized()) {
            workerSeqMgr.initialize(activeDbPath);
        }

        bool wasCancelRequested = false;
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            wasCancelRequested = m_cancelAllRequested.load(std::memory_order_acquire) ||
                                 m_cancelRequested.exchange(false, std::memory_order_acq_rel);
            if (!wasCancelRequested) {
                m_workerState.store(RenderWorkerState::Rendering, std::memory_order_release);
            }
        }

        if (wasCancelRequested) {
            task.status = RenderStatus::Cancelled;
            task.errorMessage = "Render cancelled before processing";
            for (int i = 0; i < task.trackResults.size(); ++i) {
                QVariantMap tr = task.trackResults[i].toMap();
                tr["status"] = QStringLiteral("Cancelled");
                tr["errorMessage"] = task.errorMessage;
                task.trackResults[i] = tr;
            }
            const QString parentOpId = QString("RENDER_%1").arg(task.taskId);
            core::log::LogService::instance().log(
                "Render",
                task.type == RenderType::Album ? "AlbumRender" : "TrackRender",
                "Cancelled",
                task.errorMessage,
                "RenderEngine",
                task.sourcePath,
                "{}",
                parentOpId, ""
            );
        } else {
            {
                const std::string startedId = task.taskId.toStdString();
                const std::string startedSource = task.sourcePath.toStdString();
                const int startedTotal = task.totalTracks;
                QMetaObject::invokeMethod(this, [this, startedId, startedSource, startedTotal]() {
                    emit renderTaskStarted(QString::fromStdString(startedId),
                                           QString::fromStdString(startedSource),
                                           startedTotal);
                }, Qt::QueuedConnection);
            }

            bool success = processTask(task, workerSeqMgr);
            (void)success;
        }

        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            if (task.status == RenderStatus::Cancelled &&
                !m_cancelAllRequested.load(std::memory_order_acquire)) {
                m_cancelRequested.store(false, std::memory_order_release);
            }
            m_currentTask = task;
            if (m_stopWorker.load(std::memory_order_acquire)) {
                m_isRendering.store(false, std::memory_order_release);
                m_workerState.store(RenderWorkerState::Stopping, std::memory_order_release);
            } else if (m_taskQueue.empty()) {
                m_cancelRequested.store(false, std::memory_order_release);
                m_cancelAllRequested.store(false, std::memory_order_release);
                m_isRendering.store(false, std::memory_order_release);
                m_workerState.store(RenderWorkerState::Idle, std::memory_order_release);
            } else {
                // Remaining tasks in queue: stay non-idle in Starting state for next task
                m_workerState.store(RenderWorkerState::Starting, std::memory_order_release);
                m_isRendering.store(true, std::memory_order_release);
            }
        }

        {
            const std::string finishedId = task.taskId.toStdString();
            const int finishedStatus = static_cast<int>(task.status);
            const std::string finishedOutDir = task.finalOutputDir.toStdString();
            const std::string finishedErr = task.errorMessage.toStdString();
            QMetaObject::invokeMethod(this, [this, finishedId, finishedStatus, finishedOutDir, finishedErr]() {
                emit renderTaskFinished(QString::fromStdString(finishedId),
                                        finishedStatus,
                                        QString::fromStdString(finishedOutDir),
                                        QString::fromStdString(finishedErr));
            }, Qt::QueuedConnection);
        }
    }

    workerSeqMgr.close();
    {
        std::lock_guard<std::mutex> lock(m_exitMutex);
        m_workerExited = true;
    }
    m_exitCv.notify_all();
}

bool RenderEngine::processTask(RenderTaskInfo& task, RenderSequenceManager& seqMgr) {
    const QString parentOpId = QString("RENDER_%1").arg(task.taskId);
    const QJsonArray excludedJsonArr =
        (task.type == RenderType::Album)
            ? buildExcludedUnsupportedJson(task.excludedUnsupportedFiles)
            : QJsonArray();

    if (task.type == RenderType::Album && !task.excludedUnsupportedFiles.isEmpty()) {
        QJsonObject exclDet;
        exclDet.insert(QStringLiteral("folder_path"), task.sourceFolder);
        exclDet.insert(QStringLiteral("excluded_count"), task.excludedUnsupportedFiles.size());
        exclDet.insert(QStringLiteral("excluded_files"), excludedJsonArr);
        exclDet.insert(QStringLiteral("reason"), QStringLiteral("unsupported_format"));
        core::log::LogService::instance().log(
            "Render", "AlbumEnumerationExcluded", "Warning",
            QString("Excluded %1 unsupported audio file(s) from album render (%2): %3 (reason: unsupported format)")
                .arg(task.excludedUnsupportedFiles.size())
                .arg(task.sourceFolder, task.excludedUnsupportedFiles.join(QStringLiteral(", "))),
            "Folder", task.sourceFolder,
            QString::fromUtf8(QJsonDocument(exclDet).toJson(QJsonDocument::Compact)),
            parentOpId, "",
            core::log::ErrorCode::RenderAlbumEnumerationExcluded, 0.0);
    }

    // 0. Validate output format & bit-depth compatibility upfront
    if (!RenderFormatConverter::isBitDepthSupported(task.settings.outputFormat, task.settings.bitDepth)) {
        task.status = RenderStatus::Failed;
        task.errorMessage = QStringLiteral("Selected bit depth is not supported for target output format (%1).")
                                .arg(RenderFormatConverter::extensionForFormat(task.settings.outputFormat).toUpper());
        QJsonObject preDet;
        appendAlbumExclusionDetails(preDet, task, excludedJsonArr);
        core::log::LogService::instance().log(
            "Render", "Preflight", "Failed", task.errorMessage, "RenderEngine", task.sourcePath,
            QString::fromUtf8(QJsonDocument(preDet).toJson(QJsonDocument::Compact)),
            parentOpId, ""
        );
        return false;
    }

    // 1. Pre-flight Check: Accurate PCM disk space estimation (P0-12)
    // For non-WAV formats (WAV-first pipeline), include 1 intermediate 32-bit float WAV track
    // plus all final output files. Tracks exceeding MAX_CLASSIC_WAV_BYTES automatically switch
    // to RF64 (B3) for both direct WAV outputs and intermediate 32-bit float WAVs.
    const bool needsConversion = (task.settings.outputFormat != RenderOutputFormat::Wav);
    const qint64 classicWavLimit = m_classicWavLimitBytes.load(std::memory_order_acquire);
    qint64 estimatedBytes = 0;
    qint64 maxIntermediateBytes = 0;
    const qint64 bytesPerSample = (task.settings.bitDepth == RenderBitDepth::Int16) ? 2 :
                                  ((task.settings.bitDepth == RenderBitDepth::Float32) ? 4 : 3);

    for (const auto& f : task.trackFiles) {
        QString inputPath = task.sourceFolder + "/" + f;
        double durationSec = 0.0;
        double srcRate = 48000.0;

        decoder::FFmpegAudioDecoder probeDecoder;
        if (probeDecoder.open(inputPath.toStdString())) {
            const auto& fmt = probeDecoder.formatInfo();
            if (fmt.sampleRate > 0 && fmt.totalFrames > 0) {
                durationSec = static_cast<double>(fmt.totalFrames) / fmt.sampleRate;
            }
            srcRate = fmt.sampleRate > 0 ? fmt.sampleRate : 48000.0;
            probeDecoder.close();
        } else {
            const std::string decErr = probeDecoder.lastError();
            const auto rejCodec = decoder::detectRejectedCodecFromError(decErr);
            if (rejCodec != decoder::RejectedAudioCodec::None) {
                const int32_t rejCode = decoder::rejectedCodecErrorCode(
                    rejCodec, core::log::ErrorCode::TrackOpenFailed);
                task.status = RenderStatus::Failed;
                if (rejCodec == decoder::RejectedAudioCodec::Wma) {
                    task.errorMessage = tr("Cannot render '%1': WMA audio format is not supported due to licensing policy (Error %2).")
                                            .arg(f)
                                            .arg(rejCode);
                } else if (rejCodec == decoder::RejectedAudioCodec::Dsd) {
                    task.errorMessage = tr("Cannot render '%1': DSD audio format is not supported (Error %2).")
                                            .arg(f)
                                            .arg(rejCode);
                } else {
                    task.errorMessage = tr("Cannot render '%1': AAC audio format is not supported due to licensing policy (Error %2).")
                                            .arg(f)
                                            .arg(rejCode);
                }
                QJsonObject rejDet;
                rejDet.insert(QStringLiteral("reason"),
                              QString::fromLatin1(
                                  decoder::rejectedCodecLogReason(rejCodec)));
                appendAlbumExclusionDetails(rejDet, task, excludedJsonArr);
                core::log::LogService::instance().log(
                    "Render", "Preflight", "Failed", task.errorMessage, "AudioFile", inputPath,
                    QString::fromUtf8(QJsonDocument(rejDet).toJson(QJsonDocument::Compact)),
                    parentOpId, "",
                    rejCode, 0.0
                );
                return false;
            }
            // Fallback estimation if probe fails
            QFileInfo fi(inputPath);
            durationSec = std::max<double>(180.0, static_cast<double>(fi.size()) / (44100.0 * 2.0 * 2.0));
        }

        double outRate = (task.settings.rateMode == RenderSampleRateMode::Custom && task.settings.targetSampleRate > 0.0)
                             ? task.settings.targetSampleRate : srcRate;
        qint64 pcmBytes = static_cast<qint64>(std::ceil(durationSec * outRate * 2.0 * static_cast<double>(bytesPerSample)));

        if (needsConversion) {
            const qint64 intermediatePcmBytes =
                static_cast<qint64>(std::ceil(durationSec * outRate * 2.0 * 4.0));
            const qint64 intermediateHdrBytes =
                (intermediatePcmBytes + WavFileWriter::kClassicHeaderBytes > classicWavLimit)
                    ? WavFileWriter::kRf64HeaderBytes
                    : WavFileWriter::kClassicHeaderBytes;
            const qint64 intermediateWavBytes = intermediatePcmBytes + intermediateHdrBytes;
            maxIntermediateBytes = std::max(maxIntermediateBytes, intermediateWavBytes + 1024 * 1024);
        }

        const qint64 outHdrBytes =
            (!needsConversion && pcmBytes + WavFileWriter::kClassicHeaderBytes > classicWavLimit)
                ? WavFileWriter::kRf64HeaderBytes
                : WavFileWriter::kClassicHeaderBytes;
        estimatedBytes += (pcmBytes + outHdrBytes + 1024 * 1024); // header + 1MB safety margin per file
    }

    if (needsConversion) {
        estimatedBytes += maxIntermediateBytes;
    }

    const QString targetRoot = task.workspaceFolder.isEmpty() ? task.sourceFolder : task.workspaceFolder;

    QString preflightError;
    if (!validatePreflight(targetRoot, estimatedBytes, preflightError)) {
        task.status = RenderStatus::Failed;
        task.errorMessage = preflightError;
        QJsonObject failDet;
        failDet.insert(QStringLiteral("error"), preflightError);
        appendAlbumExclusionDetails(failDet, task, excludedJsonArr);
        core::log::LogService::instance().log(
            "Render",
            task.type == RenderType::Album ? "AlbumRender" : "TrackRender",
            "Failed",
            QString("Pre-flight check failed: %1").arg(preflightError),
            "FileSystem",
            targetRoot,
            QString::fromUtf8(QJsonDocument(failDet).toJson(QJsonDocument::Compact)),
            parentOpId, ""
        );
        return false;
    }

    // P1-RND-01: In Album Render, detect duplicate output filenames upfront to prevent overwriting
    if (task.type == RenderType::Album && task.trackFiles.size() > 1) {
        QSet<QString> seenOutputNames;
        for (const auto& f : task.trackFiles) {
            const QString outName = RenderSettings::resolveOutputFilename(f, task.settings.outputFormat);
            const QString key = outName.toLower();
            if (seenOutputNames.contains(key)) {
                task.status = RenderStatus::Failed;
                task.errorMessage = QString("Duplicate output track base name detected in album: '%1'. "
                                            "Render aborted to prevent data overwrite.")
                                        .arg(outName);
                QJsonObject dupDet;
                dupDet.insert(QStringLiteral("duplicate_output_file"), outName);
                appendAlbumExclusionDetails(dupDet, task, excludedJsonArr);
                core::log::LogService::instance().log(
                    "Render", "AlbumRender", "Failed", task.errorMessage, "AudioFile", task.sourceFolder,
                    QString::fromUtf8(QJsonDocument(dupDet).toJson(QJsonDocument::Compact)),
                    parentOpId, ""
                );
                return false;
            }
            seenOutputNames.insert(key);
        }
    }

    // 2. Allocate non-reusable serial letter via worker-owned manager (P0-01, P0-02, v3.8 workspace-unit)
    task.serial = seqMgr.allocateNextSerial(targetRoot);
    if (task.serial.isEmpty()) {
        task.status = RenderStatus::Failed;
        task.errorMessage = "Failed to allocate render sequence number (database initialization or transaction error).";
        core::log::LogService::instance().log(
            "Render", "AllocateSerial", "Failed", task.errorMessage, "Database", targetRoot, "{}",
            parentOpId, ""
        );
        return false;
    }

    QDateTime now = QDateTime::currentDateTime();
    QString folderSuffix = RenderSequenceManager::formatFolderName(task.serial, now);

    if (task.stagingDir.isEmpty()) {
        task.stagingDir = targetRoot + "/.desk32_staging_" + folderSuffix;
    }
    if (task.finalOutputDir.isEmpty()) {
        task.finalOutputDir = targetRoot + "/" + folderSuffix;
    }
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        if (m_currentTask.taskId == task.taskId) {
            m_currentTask = task;
        }
    }

    // A-3 / SYS-08: Validate output and staging containment inside source folder on same filesystem
    QString containmentErr;
    if (!validateOutputContainment(task, containmentErr)) {
        task.status = RenderStatus::Failed;
        task.errorMessage = containmentErr;
        core::log::LogService::instance().log(
            "Render", "ContainmentCheck", "Failed", task.errorMessage, "FileSystem", task.finalOutputDir, "{}",
            parentOpId, ""
        );
        return false;
    }

    // P2-RND-02: Pre-flight check for final output directory collision (never overwrite or touch existing)
    if (QFileInfo::exists(task.finalOutputDir)) {
        task.status = RenderStatus::Failed;
        task.errorMessage = QString("Final output directory already exists: %1. "
                                    "Render aborted to prevent collision with existing data.")
                                .arg(task.finalOutputDir);
        core::log::LogService::instance().log(
            "Render", "Preflight", "Failed", task.errorMessage, "FileSystem", task.finalOutputDir, "{}",
            parentOpId, ""
        );
        return false;
    }

    // P2-RND-02: Staging directory must also not pre-exist
    if (QFileInfo::exists(task.stagingDir)) {
        task.status = RenderStatus::Failed;
        task.errorMessage = QString("Staging directory already exists: %1. "
                                    "Render aborted to prevent collision.")
                                .arg(task.stagingDir);
        core::log::LogService::instance().log(
            "Render", "Preflight", "Failed", task.errorMessage, "FileSystem", task.stagingDir, "{}",
            parentOpId, ""
        );
        return false;
    }

    // Create staging folder
    if (!QDir().mkpath(task.stagingDir)) {
        task.status = RenderStatus::Failed;
        task.errorMessage = "Failed to create temporary staging directory: " + task.stagingDir;
        core::log::LogService::instance().log(
            "Render", "CreateStagingDir", "Failed", task.errorMessage, "FileSystem", task.stagingDir, "{}",
            parentOpId, ""
        );
        return false;
    }

    const auto renderJobStart = std::chrono::steady_clock::now();
    {
        QJsonObject jobDet;
        jobDet.insert(QStringLiteral("input_path"), task.sourceFolder);
        jobDet.insert(QStringLiteral("output_dir"), task.finalOutputDir);
        jobDet.insert(QStringLiteral("staging_dir"), task.stagingDir);
        jobDet.insert(QStringLiteral("serial"), task.serial);
        jobDet.insert(QStringLiteral("total_tracks"), task.totalTracks);
        appendAlbumExclusionDetails(jobDet, task, excludedJsonArr);
        jobDet.insert(QStringLiteral("enable_master_dsp"), task.settings.enableMasterDsp);
        jobDet.insert(QStringLiteral("include_peq"), task.settings.includePeq);
        jobDet.insert(QStringLiteral("dsp_snapshot_enabled"), task.settings.enableMasterDsp && task.dspSnapshot.enabled);
        jobDet.insert(QStringLiteral("dsp_peq_enabled"), task.settings.enableMasterDsp && task.dspSnapshot.enabled && task.settings.includePeq && task.dspSnapshot.peqEnabled);
        jobDet.insert(QStringLiteral("dsp_geq_enabled"), task.settings.enableMasterDsp && task.dspSnapshot.enabled && task.settings.includeGeq && task.dspSnapshot.geqEnabled);
        jobDet.insert(QStringLiteral("dsp_hpf_enabled"), task.settings.enableMasterDsp && task.dspSnapshot.enabled && task.settings.includeFilter && task.dspSnapshot.hpfEnabled);
        jobDet.insert(QStringLiteral("dsp_lpf_enabled"), task.settings.enableMasterDsp && task.dspSnapshot.enabled && task.settings.includeFilter && task.dspSnapshot.lpfEnabled);
        jobDet.insert(QStringLiteral("dsp_comp_enabled"), task.settings.enableMasterDsp && task.dspSnapshot.enabled && task.settings.includeCompressor && task.dspSnapshot.compEnabled);
        jobDet.insert(QStringLiteral("dsp_rev_enabled"), task.settings.enableMasterDsp && task.dspSnapshot.enabled && task.settings.includeReverb && task.dspSnapshot.reverbEnabled);
        jobDet.insert(QStringLiteral("dsp_lim_enabled"), task.settings.enableMasterDsp && task.dspSnapshot.enabled && task.settings.includeLimiter && task.dspSnapshot.limiterEnabled);
        jobDet.insert(QStringLiteral("snapshot_peq"), buildPeqDigest(task.dspSnapshot));
        jobDet.insert(QStringLiteral("apply_dither"), task.settings.applyDither);
        jobDet.insert(QStringLiteral("output_format"), RenderFormatConverter::extensionForFormat(task.settings.outputFormat));
        jobDet.insert(QStringLiteral("bit_depth"), static_cast<int>(task.settings.bitDepth));
        jobDet.insert(QStringLiteral("rate_mode"), static_cast<int>(task.settings.rateMode));
        jobDet.insert(QStringLiteral("available_bytes"), QStorageInfo(task.sourceFolder).bytesAvailable());
        jobDet.insert(QStringLiteral("external_insert_excluded"), task.dspSnapshot.externalInsertWasActiveInLive);
        core::log::LogService::instance().log(
            "Render",
            task.type == RenderType::Album ? "AlbumRender" : "TrackRender",
            "Info",
            QString("Starting render: %1 files into folder %2 [Serial: %3, Staging: %4]")
                .arg(task.totalTracks).arg(folderSuffix, task.serial, task.stagingDir),
            "RenderEngine",
            task.finalOutputDir,
            QString::fromUtf8(QJsonDocument(jobDet).toJson(QJsonDocument::Compact)),
            parentOpId, ""
        );
        if (task.dspSnapshot.externalInsertWasActiveInLive) {
            const QString insertLabel = task.dspSnapshot.externalInsertNodeName.empty()
                                            ? QStringLiteral("ExternalInsert")
                                            : QString::fromStdString(task.dspSnapshot.externalInsertNodeName);
            const QString extWarn = QString("External Insert '%1' was active in live monitoring and is excluded from offline render per §6.6.")
                                        .arg(insertLabel);
            task.warningMessage = task.warningMessage.isEmpty()
                                      ? extWarn
                                      : (task.warningMessage + QStringLiteral("\n") + extWarn);
            core::log::LogService::instance().log(
                "Render", "ExternalInsertExcluded", "Warning",
                extWarn, "RenderEngine", insertLabel, "{}",
                parentOpId, "");
        }
    }

    // 3. Render tracks sequentially
    if (auto hook = getTestTaskHook()) {
        (*hook)(task.taskId, RenderWorkerState::Rendering, m_cancelRequested);
    }

    bool allTracksOk = true;
    int32_t failedTrackErrCode = 0;
    RenderTrackExecStats failedTrackStats;

    for (int i = 0; i < task.trackFiles.size(); ++i) {
        const QString trackOpId = QString("%1_TRACK_%2").arg(parentOpId).arg(i + 1);
        if (m_cancelRequested.load(std::memory_order_acquire) ||
            m_cancelAllRequested.load(std::memory_order_acquire)) {
            task.status = RenderStatus::Cancelled;
            task.errorMessage = "Render cancelled during processing.";
            if (i < task.trackResults.size()) {
                QVariantMap tr = task.trackResults[i].toMap();
                tr["status"] = QStringLiteral("Cancelled");
                tr["errorMessage"] = task.errorMessage;
                task.trackResults[i] = tr;
            }
            allTracksOk = false;
            break;
        }

        const QString& trackFile = task.trackFiles[i];
        task.currentTrackIndex = i;
        task.currentTrackName = trackFile;
        task.progress = (task.totalTracks > 0) ? (static_cast<double>(i) / task.totalTracks) : 0.0;
        if (i < task.trackResults.size()) {
            QVariantMap tr = task.trackResults[i].toMap();
            tr["status"] = QStringLiteral("Processing");
            task.trackResults[i] = tr;
        }
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            if (m_currentTask.taskId == task.taskId) {
                m_currentTask = task;
            }
        }

        QString inputFilePath = task.sourceFolder + "/" + trackFile;
        QString outFileName = RenderSettings::resolveOutputFilename(trackFile, task.settings.outputFormat);
        QString outputFilePath = task.stagingDir + "/" + outFileName;

        // P1-RND-01: Ensure destination file does not already exist in staging directory
        if (QFileInfo::exists(outputFilePath)) {
            allTracksOk = false;
            task.status = RenderStatus::Failed;
            task.errorMessage = QString("Output file already exists in staging directory: %1. "
                                        "Render aborted to prevent data overwrite.")
                                    .arg(outputFilePath);
            if (i < task.trackResults.size()) {
                QVariantMap tr = task.trackResults[i].toMap();
                tr["status"] = QStringLiteral("Failed");
                tr["errorMessage"] = task.errorMessage;
                task.trackResults[i] = tr;
            }
            core::log::LogService::instance().log(
                "Render", "RenderTrack", "Failed",
                QString("Track failed: %1 - %2").arg(trackFile, task.errorMessage),
                "AudioFile", inputFilePath, "{}",
                trackOpId, parentOpId
            );
            break;
        }

        double trackFraction = 0.0;
        QString trackError;

        {
            const std::string progId = task.taskId.toStdString();
            const double progVal = static_cast<double>(i) / task.totalTracks;
            const int progIdx = i + 1;
            const int progTotal = task.totalTracks;
            const std::string progFile = trackFile.toStdString();
            QMetaObject::invokeMethod(this, [this, progId, progVal, progIdx, progTotal, progFile]() {
                emit renderProgressUpdated(QString::fromStdString(progId),
                                           progVal, progIdx, progTotal,
                                           QString::fromStdString(progFile));
            }, Qt::QueuedConnection);
        }

        double lastReportedFraction = 0.0;
        auto onBlockProgress = [&](double frac) {
            if (frac - lastReportedFraction >= 0.05 || frac >= 0.999) {
                lastReportedFraction = frac;
                const double overallProg = (static_cast<double>(i) + std::clamp(frac, 0.0, 1.0)) /
                                           std::max(1, task.totalTracks);
                task.progress = overallProg;
                {
                    std::lock_guard<std::mutex> lock(m_queueMutex);
                    if (m_currentTask.taskId == task.taskId) {
                        m_currentTask.progress = overallProg;
                    }
                }
                const std::string progId = task.taskId.toStdString();
                const int progIdx = i + 1;
                const int progTotal = task.totalTracks;
                const std::string progFile = trackFile.toStdString();
                QMetaObject::invokeMethod(this, [this, progId, overallProg, progIdx, progTotal, progFile]() {
                    emit renderProgressUpdated(QString::fromStdString(progId),
                                               overallProg, progIdx, progTotal,
                                               QString::fromStdString(progFile));
                }, Qt::QueuedConnection);
            }
        };

        const auto trackStart = std::chrono::steady_clock::now();
        RenderTrackExecStats execStats;
        bool ok = false;
        if (!needsConversion) {
            ok = renderSingleFile(inputFilePath, outputFilePath, task.settings,
                                  task.dspSnapshot, m_cancelRequested, trackFraction, trackError,
                                  onBlockProgress, true, &execStats);
        } else {
            // WAV-first conversion pipeline (2026-11-30 decision):
            // 1) Render intermediate 32-bit IEEE float WAV in staging (no quantization/dither)
            // 2) Quantize (+ single TPDF dither if enabled) and encode via FFmpeg into target format
            // 3) Delete intermediate WAV immediately on success before moving to next track
            const QString intermediateWavPath =
                task.stagingDir + QStringLiteral("/.desk32_intermediate_%1.wav").arg(i + 1);
            RenderSettings intermediateSettings = task.settings;
            intermediateSettings.outputFormat = RenderOutputFormat::Wav;
            intermediateSettings.bitDepth = RenderBitDepth::Float32;
            intermediateSettings.applyDither = false;

            auto onRenderStageProgress = [&](double frac) {
                onBlockProgress(std::clamp(frac, 0.0, 1.0) * kRenderStageProgressWeight);
            };
            // Preserve unclamped float32 headroom in intermediate WAV for integer targets
            // so negative full-scale clipping (-8388608 / -32768) matches direct WAV PCM bit-for-bit.
            // For WavPack Float32, clamp identically to direct WAV Float32.
            const bool clampIntermediateFloat32 = (task.settings.bitDepth == RenderBitDepth::Float32);
            ok = renderSingleFile(inputFilePath, intermediateWavPath, intermediateSettings,
                                  task.dspSnapshot, m_cancelRequested, trackFraction, trackError,
                                  onRenderStageProgress, clampIntermediateFloat32, &execStats);

            if (ok && execStats.usedRf64) {
                QJsonObject rf64Det;
                rf64Det.insert(QStringLiteral("input_path"), inputFilePath);
                rf64Det.insert(QStringLiteral("intermediate_wav_path"), intermediateWavPath);
                rf64Det.insert(QStringLiteral("final_output_path"), task.finalOutputDir + "/" + outFileName);
                rf64Det.insert(QStringLiteral("output_format"),
                               RenderFormatConverter::extensionForFormat(task.settings.outputFormat));
                rf64Det.insert(QStringLiteral("intermediate_bytes"), QFileInfo(intermediateWavPath).size());
                rf64Det.insert(QStringLiteral("wav_format"), QStringLiteral("RF64"));
                core::log::LogService::instance().log(
                    "Render", "Rf64Intermediate", "Info",
                    QString("Intermediate 32-bit float WAV exceeded classic RIFF limit; wrote RF64 for conversion to %1: %2")
                        .arg(RenderFormatConverter::extensionForFormat(task.settings.outputFormat).toUpper(),
                             task.finalOutputDir + "/" + outFileName),
                    "AudioFile", task.finalOutputDir + "/" + outFileName,
                    QString::fromUtf8(QJsonDocument(rf64Det).toJson(QJsonDocument::Compact)),
                    trackOpId, parentOpId
                );
            }

            if (ok && (m_cancelRequested.load(std::memory_order_acquire) ||
                       m_cancelAllRequested.load(std::memory_order_acquire))) {
                ok = false;
            }

            if (ok) {
                if (auto convHook = getTestConvertHook()) {
                    ok = (*convHook)(i, intermediateWavPath, outputFilePath, m_cancelRequested, trackError);
                }
            }

            if (ok) {
                RenderFormatConverter::Options convOpts;
                convOpts.outputFormat = task.settings.outputFormat;
                convOpts.bitDepth = task.settings.bitDepth;
                convOpts.applyDither = task.settings.applyDither;

                auto onConvertStageProgress = [&](double frac) {
                    onBlockProgress(kRenderStageProgressWeight +
                                    std::clamp(frac, 0.0, 1.0) * kConvertStageProgressWeight);
                };
                ok = RenderFormatConverter::convert(intermediateWavPath,
                                                    outputFilePath,
                                                    convOpts,
                                                    m_cancelRequested,
                                                    trackError,
                                                    onConvertStageProgress);
            }

            if (ok) {
                if (!QFile::remove(intermediateWavPath)) {
                    ok = false;
                    trackError = QStringLiteral("Failed to remove intermediate staging WAV: %1")
                                     .arg(intermediateWavPath);
                }
            } else {
                QFile::remove(intermediateWavPath);
            }
        }
        const double trackDurMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - trackStart).count();

        if (!ok) {
            allTracksOk = false;
            if (m_cancelRequested.load(std::memory_order_acquire) ||
                m_cancelAllRequested.load(std::memory_order_acquire)) {
                task.status = RenderStatus::Cancelled;
                task.errorMessage = "Render cancelled during processing: " + trackFile;
                if (i < task.trackResults.size()) {
                    QVariantMap tr = task.trackResults[i].toMap();
                    tr["status"] = QStringLiteral("Cancelled");
                    tr["errorMessage"] = task.errorMessage;
                    task.trackResults[i] = tr;
                }
                QJsonObject trDet;
                trDet.insert(QStringLiteral("input_path"), inputFilePath);
                trDet.insert(QStringLiteral("output_path"), outputFilePath);
                core::log::LogService::instance().log(
                    "Render", "RenderTrack", "Cancelled",
                    QString("Track cancelled: %1").arg(trackFile),
                    "AudioFile", inputFilePath,
                    QString::fromUtf8(QJsonDocument(trDet).toJson(QJsonDocument::Compact)),
                    trackOpId, parentOpId,
                    core::log::ErrorCode::RenderCancelled, trackDurMs
                );
            } else {
                task.status = RenderStatus::Failed;
                task.errorMessage = QString("Render failed on track %1: %2").arg(trackFile, trackError);
                if (i < task.trackResults.size()) {
                    QVariantMap tr = task.trackResults[i].toMap();
                    tr["status"] = QStringLiteral("Failed");
                    tr["errorMessage"] = trackError;
                    task.trackResults[i] = tr;
                }
                const auto rejCodec =
                    decoder::detectRejectedCodecFromError(trackError.toStdString());
                int32_t trackErrCode = decoder::rejectedCodecErrorCode(
                    rejCodec, core::log::ErrorCode::RenderWriteFailed);
                if (rejCodec == decoder::RejectedAudioCodec::None && execStats.errorCode != 0) {
                    trackErrCode = execStats.errorCode;
                }
                failedTrackErrCode = trackErrCode;
                failedTrackStats = execStats;

                QJsonObject trDet;
                trDet.insert(QStringLiteral("input_path"), inputFilePath);
                trDet.insert(QStringLiteral("output_path"), outputFilePath);
                trDet.insert(QStringLiteral("stage"), QStringLiteral("render_track"));
                if (rejCodec != decoder::RejectedAudioCodec::None) {
                    trDet.insert(QStringLiteral("reason"),
                                 QString::fromLatin1(
                                     decoder::rejectedCodecLogReason(rejCodec)));
                } else if (execStats.integrityFailed) {
                    trDet.insert(QStringLiteral("reason"), execStats.failureReason);
                    appendInputIntegrityDetails(trDet, execStats);
                }
                trDet.insert(QStringLiteral("error_detail"), trackError);
                core::log::LogService::instance().log(
                    "Render", "RenderTrack", "Failed",
                    QString("Track failed: %1 - %2").arg(trackFile, task.errorMessage),
                    "AudioFile", inputFilePath,
                    QString::fromUtf8(QJsonDocument(trDet).toJson(QJsonDocument::Compact)),
                    trackOpId, parentOpId,
                    trackErrCode, trackDurMs
                );
            }
            break;
        }

        if (i < task.trackResults.size()) {
            QVariantMap tr = task.trackResults[i].toMap();
            tr["status"] = QStringLiteral("Completed");
            tr["outputFilePath"] = task.finalOutputDir + "/" + outFileName;
            task.trackResults[i] = tr;
        }
        task.progress = static_cast<double>(i + 1) / task.totalTracks;
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            if (m_currentTask.taskId == task.taskId) {
                m_currentTask = task;
            }
        }

        {
            const QString finalTrackPath = task.finalOutputDir + "/" + outFileName;
            const qint64 finalOutputBytes = QFileInfo(outputFilePath).size();
            if (!needsConversion && execStats.usedRf64) {
                QJsonObject rf64Det;
                rf64Det.insert(QStringLiteral("input_path"), inputFilePath);
                rf64Det.insert(QStringLiteral("staging_path"), outputFilePath);
                rf64Det.insert(QStringLiteral("final_output_path"), finalTrackPath);
                rf64Det.insert(QStringLiteral("output_bytes"), finalOutputBytes);
                rf64Det.insert(QStringLiteral("wav_format"), QStringLiteral("RF64"));
                core::log::LogService::instance().log(
                    "Render", "Rf64Output", "Info",
                    QString("WAV output exceeded classic RIFF limit; wrote RF64 format: %1").arg(finalTrackPath),
                    "AudioFile", finalTrackPath,
                    QString::fromUtf8(QJsonDocument(rf64Det).toJson(QJsonDocument::Compact)),
                    trackOpId, parentOpId
                );
            }

            if (execStats.expectedFrames <= 0) {
                QJsonObject unkDet;
                unkDet.insert(QStringLiteral("input_path"), inputFilePath);
                unkDet.insert(QStringLiteral("expected_frames"), QJsonValue(QJsonValue::Null));
                unkDet.insert(QStringLiteral("decoded_frames"),
                              static_cast<qint64>(execStats.inputDecodedFrames));
                unkDet.insert(QStringLiteral("codec_name"), execStats.codecName);
                unkDet.insert(QStringLiteral("codec_class"), execStats.codecClass);
                unkDet.insert(QStringLiteral("reason"), QStringLiteral("expected_frames_unknown"));
                core::log::LogService::instance().log(
                    "Render", "RenderTrackLengthUnknown", "Info",
                    QString("Expected frame count is unknown (0) for '%1'; skipped input length verification (decoded %2 frames).")
                        .arg(trackFile)
                        .arg(execStats.inputDecodedFrames),
                    "AudioFile", inputFilePath,
                    QString::fromUtf8(QJsonDocument(unkDet).toJson(QJsonDocument::Compact)),
                    trackOpId, parentOpId
                );
            }

            QJsonObject trDet;
            trDet.insert(QStringLiteral("input_path"), inputFilePath);
            trDet.insert(QStringLiteral("output_path"), outputFilePath);
            trDet.insert(QStringLiteral("final_output_path"), finalTrackPath);
            trDet.insert(QStringLiteral("output_bytes"), finalOutputBytes);
            trDet.insert(QStringLiteral("frames_processed"), static_cast<qint64>(execStats.framesProcessed));
            appendInputIntegrityDetails(trDet, execStats);
            trDet.insert(QStringLiteral("chain_enabled"), execStats.chainEnabled);
            trDet.insert(QStringLiteral("chain_peq_enabled"), execStats.chainPeqEnabled);
            trDet.insert(QStringLiteral("chain_peq"), execStats.chainPeqDigest);
            trDet.insert(QStringLiteral("dsp_samples_modified"), static_cast<qint64>(execStats.dspSamplesModified));
            trDet.insert(QStringLiteral("dsp_max_abs_diff"), execStats.dspMaxAbsDiff);
            const double totalSamples = static_cast<double>(execStats.framesProcessed) * 2.0;
            const double rmsDiff = (totalSamples > 0.0 && execStats.dspDiffSumSq > 0.0)
                                       ? std::sqrt(execStats.dspDiffSumSq / totalSamples)
                                       : 0.0;
            trDet.insert(QStringLiteral("dsp_rms_diff_dbfs"),
                         rmsDiff > 0.0 ? (20.0 * std::log10(rmsDiff)) : -999.0);
            trDet.insert(QStringLiteral("dither_applied"),
                         task.settings.applyDither && (task.settings.bitDepth != RenderBitDepth::Float32));
            if (!needsConversion) {
                trDet.insert(QStringLiteral("rf64"), execStats.usedRf64);
                trDet.insert(QStringLiteral("wav_format"),
                             execStats.usedRf64 ? QStringLiteral("RF64") : QStringLiteral("RIFF"));
            } else {
                trDet.insert(QStringLiteral("intermediate_rf64"), execStats.usedRf64);
            }
            QString trackMsg = QString("Rendered track %1/%2: %3").arg(i + 1).arg(task.totalTracks).arg(trackFile);
            if (execStats.usedRf64) {
                trackMsg += needsConversion ? QStringLiteral(" [intermediate RF64]")
                                            : QStringLiteral(" [RF64]");
            }
            core::log::LogService::instance().log(
                "Render", "RenderTrack", "Success",
                trackMsg,
                "AudioFile", inputFilePath,
                QString::fromUtf8(QJsonDocument(trDet).toJson(QJsonDocument::Compact)),
                trackOpId, parentOpId,
                0, trackDurMs
            );
        }

        {
            const std::string progId = task.taskId.toStdString();
            const double progVal = static_cast<double>(i + 1) / task.totalTracks;
            const int progIdx = i + 1;
            const int progTotal = task.totalTracks;
            const std::string progFile = trackFile.toStdString();
            QMetaObject::invokeMethod(this, [this, progId, progVal, progIdx, progTotal, progFile]() {
                emit renderProgressUpdated(QString::fromStdString(progId),
                                           progVal, progIdx, progTotal,
                                           QString::fromStdString(progFile));
            }, Qt::QueuedConnection);
        }
    }

    // 4. Transaction Resolution: Rollback vs Commit (P0-12)
    QFileInfo stagingFi(task.stagingDir);
    bool isValidStaging = task.stagingDir.startsWith(targetRoot) &&
                          stagingFi.fileName().startsWith(".desk32_staging_");

    if (!allTracksOk || task.status == RenderStatus::Cancelled || task.status == RenderStatus::Failed) {
        // Rollback: delete all staged files and staging directory strictly within job scope
        task.rollbackPerformed = true;
        task.renderedFiles.clear();
        if (isValidStaging && stagingFi.exists()) {
            bool removed = QDir(task.stagingDir).removeRecursively();
            task.rollbackSucceeded = removed;
            if (!removed) {
                QString rollbackErr = QString("Rollback failed: unable to delete temporary staging directory: %1")
                                          .arg(task.stagingDir);
                task.errorMessage = task.errorMessage.isEmpty() ? rollbackErr : (task.errorMessage + " | " + rollbackErr);
                core::log::LogService::instance().log(
                    "Render", "Rollback", "Warning", rollbackErr, "FileSystem", task.stagingDir, "{}",
                    parentOpId, ""
                );
            } else {
                core::log::LogService::instance().log(
                    "Render", "Rollback", "Success",
                    "Rollback completed: deleted staging directory without modifying existing files.",
                    "FileSystem", task.stagingDir, "{}",
                    parentOpId, ""
                );
            }
        }
        QJsonObject failEndDet;
        appendAlbumExclusionDetails(failEndDet, task, excludedJsonArr);
        if (task.status == RenderStatus::Failed && failedTrackStats.integrityFailed) {
            failEndDet.insert(QStringLiteral("reason"), failedTrackStats.failureReason);
            appendInputIntegrityDetails(failEndDet, failedTrackStats);
        }
        core::log::LogService::instance().log(
            "Render",
            task.type == RenderType::Album ? "AlbumRender" : "TrackRender",
            task.status == RenderStatus::Cancelled ? "Cancelled" : "Failed",
            task.errorMessage,
            "RenderEngine",
            task.finalOutputDir,
            QString::fromUtf8(QJsonDocument(failEndDet).toJson(QJsonDocument::Compact)),
            parentOpId, "",
            task.status == RenderStatus::Cancelled
                ? core::log::ErrorCode::RenderCancelled
                : failedTrackErrCode
        );
        return false;
    }

    // Commit: Rename staging directory to final output directory
    bool committed = false;
    if (isValidStaging && stagingFi.exists()) {
        committed = QDir().rename(task.stagingDir, task.finalOutputDir);
    }

    if (committed && !task.workspaceFolder.isEmpty()) {
        desk32::engine::workspace::WorkspaceManager::instance().refreshIndexAfterInternalWrite();
    }

    if (!committed) {
        task.status = RenderStatus::Failed;
        task.errorMessage = "Failed to commit staging directory to final output directory: " + task.finalOutputDir;
        task.rollbackPerformed = true;
        task.renderedFiles.clear();
        if (isValidStaging && stagingFi.exists()) {
            bool removed = QDir(task.stagingDir).removeRecursively();
            task.rollbackSucceeded = removed;
            if (!removed) {
                QString rollbackErr = QString("Rollback failed after commit failure: unable to delete %1").arg(task.stagingDir);
                task.errorMessage += " | " + rollbackErr;
                core::log::LogService::instance().log("Render", "Rollback", "Warning", rollbackErr, "FileSystem", task.stagingDir, "{}", parentOpId, "");
            }
        }
        core::log::LogService::instance().log(
            "Render", "Commit", "Failed", task.errorMessage, "FileSystem", task.finalOutputDir, "{}",
            parentOpId, ""
        );
        return false;
    }

    task.status = RenderStatus::Completed;
    task.progress = 1.0;
    task.renderedFiles.clear();
    for (int i = 0; i < task.trackFiles.size(); ++i) {
        QString finalPath = task.finalOutputDir + "/" +
                            RenderSettings::resolveOutputFilename(task.trackFiles[i], task.settings.outputFormat);
        task.renderedFiles.append(finalPath);
        if (i < task.trackResults.size()) {
            QVariantMap tr = task.trackResults[i].toMap();
            tr["status"] = QStringLiteral("Completed");
            tr["outputFilePath"] = finalPath;
            task.trackResults[i] = tr;
        }
    }

    const double jobDurMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - renderJobStart).count();
    {
        QJsonObject jobDet;
        jobDet.insert(QStringLiteral("output_dir"), task.finalOutputDir);
        jobDet.insert(QStringLiteral("serial"), task.serial);
        jobDet.insert(QStringLiteral("total_tracks"), task.totalTracks);
        jobDet.insert(QStringLiteral("rendered_count"), static_cast<int>(task.renderedFiles.size()));
        appendAlbumExclusionDetails(jobDet, task, excludedJsonArr);
        core::log::LogService::instance().log(
            "Render",
            task.type == RenderType::Album ? "AlbumRender" : "TrackRender",
            "Success",
            QString("Render completed successfully: %1 tracks written to %2")
                .arg(task.totalTracks).arg(task.finalOutputDir),
            "RenderEngine",
            task.finalOutputDir,
            QString::fromUtf8(QJsonDocument(jobDet).toJson(QJsonDocument::Compact)),
            parentOpId, "",
            0, jobDurMs
        );
    }

    return true;
}

bool RenderEngine::renderSingleFile(const QString& inputFilePath,
                                    const QString& outputFilePath,
                                    const RenderSettings& settings,
                                    const RenderDspSnapshot& dspSnapshot,
                                    std::atomic<bool>& cancelFlag,
                                    double& outProgressFraction,
                                    QString& outError,
                                    const std::function<void(double)>& onProgress,
                                    bool clampFloat32,
                                    RenderTrackExecStats* outExecStats)
{
    decoder::FFmpegAudioDecoder decoder;
    if (!decoder.open(inputFilePath.toStdString())) {
        const std::string decErr = decoder.lastError();
        const auto rejCodec = decoder::detectRejectedCodecFromError(decErr);
        if (rejCodec == decoder::RejectedAudioCodec::Wma) {
            outError = tr("WMA audio format is not supported due to licensing policy (Error %1).")
                           .arg(core::log::ErrorCode::TrackWmaCodecRejected);
        } else if (rejCodec == decoder::RejectedAudioCodec::Dsd) {
            outError = tr("DSD audio format is not supported (Error %1).")
                           .arg(core::log::ErrorCode::TrackDsdCodecRejected);
        } else if (rejCodec == decoder::RejectedAudioCodec::Aac) {
            outError = tr("AAC audio format is not supported due to licensing policy (Error %1).")
                           .arg(core::log::ErrorCode::TrackAacCodecRejected);
        } else if (!decErr.empty()) {
            outError = QString("Failed to open input audio file (%1): %2")
                           .arg(QString::fromStdString(decErr), inputFilePath);
        } else {
            outError = "Failed to open input audio file with FFmpegAudioDecoder: " + inputFilePath;
        }
        return false;
    }

    const auto& info = decoder.formatInfo();
    double sourceRate = info.sampleRate > 0 ? info.sampleRate : 48000.0;
    double targetRate = (settings.rateMode == RenderSampleRateMode::Custom && settings.targetSampleRate > 0.0)
                            ? settings.targetSampleRate : sourceRate;

    // Resampler setup
    std::unique_ptr<dsp::Resampler> resampler;
    bool needsResample = std::abs(sourceRate - targetRate) > 0.01;
    if (needsResample) {
        resampler = std::make_unique<dsp::Resampler>();
        if (!resampler->configure(sourceRate, targetRate, 2, dsp::ResamplerQuality::VeryHigh)) {
            outError = "Failed to configure SoXR resampler for target rate " + QString::number(targetRate);
            return false;
        }
    }

    // RenderChain setup: heap-allocated (~1.67 MB due to reverb delay lines) and configured
    // strictly from job's immutable snapshot (P0-03)
    auto chainPtr = std::make_unique<RenderChain>();
    RenderChain& chain = *chainPtr;
    if (settings.enableMasterDsp) {
        chain.applySnapshot(dspSnapshot, targetRate);
        if (!settings.includePeq) chain.peq().setEnabled(false);
        if (!settings.includeGeq) chain.geq().setEnabled(false);
        if (!settings.includeFilter) {
            chain.filter().setHpfEnabled(false);
            chain.filter().setLpfEnabled(false);
        }
        if (!settings.includeCompressor) chain.compressor().setEnabled(false);
        if (!settings.includeReverb) chain.reverb().setEnabled(false);
        if (!settings.includeLimiter) chain.limiter().setEnabled(false);
    } else {
        chain.configure(targetRate);
        chain.setEnabled(false);
    }

    const InputIntegrityPolicy integrityPolicy = classifyInputCodecTolerance(info.codecName, sourceRate);
    if (outExecStats) {
        outExecStats->chainEnabled = chain.isEnabled();
        outExecStats->chainPeqEnabled = chain.isEnabled() && chain.peq().isEnabled();
        outExecStats->chainPeqDigest = buildPeqDigest(chain.peq(), outExecStats->chainPeqEnabled);
        outExecStats->framesProcessed = 0;
        outExecStats->dspSamplesModified = 0;
        outExecStats->dspMaxAbsDiff = 0.0;
        outExecStats->dspDiffSumSq = 0.0;
        outExecStats->usedRf64 = false;
        outExecStats->expectedFrames = (info.totalFrames > 0) ? info.totalFrames : 0;
        outExecStats->inputDecodedFrames = 0;
        outExecStats->shortfallFrames = 0;
        outExecStats->toleranceFrames = integrityPolicy.toleranceFrames;
        outExecStats->codecName = integrityPolicy.codecName;
        outExecStats->codecClass = integrityPolicy.codecClass;
        outExecStats->integrityFailed = false;
        outExecStats->errorCode = 0;
        outExecStats->failureReason.clear();
    }

    // WavFileWriter setup (B3: auto-switch to RF64 when exceeding classic WAV limit)
    WavFileWriter writer;
    const qint64 classicWavLimit = m_classicWavLimitBytes.load(std::memory_order_acquire);
    writer.setClassicWavLimitBytesForTest(classicWavLimit);
    WavBitDepth depth = WavBitDepth::Int24;
    if (settings.bitDepth == RenderBitDepth::Int16) depth = WavBitDepth::Int16;
    else if (settings.bitDepth == RenderBitDepth::Float32) depth = WavBitDepth::Float32;

    bool preselectRf64 = false;
    if (info.totalFrames > 0 && sourceRate > 0.0) {
        const double expectedOutFrames = needsResample
            ? (static_cast<double>(info.totalFrames) * (targetRate / sourceRate))
            : static_cast<double>(info.totalFrames);
        const qint64 bps = (depth == WavBitDepth::Int16) ? 2 :
                           ((depth == WavBitDepth::Float32) ? 4 : 3);
        const qint64 expectedDataBytes = static_cast<qint64>(std::ceil(expectedOutFrames)) * 2LL * bps;
        preselectRf64 = (expectedDataBytes + WavFileWriter::kClassicHeaderBytes) > classicWavLimit;
    }

    if (!writer.open(outputFilePath, targetRate, depth, clampFloat32, preselectRf64)) {
        outError = "Failed to open WAV file for writing: " + outputFilePath;
        return false;
    }

    constexpr size_t BLOCK_FRAMES = 4096;
    alignas(64) std::array<double, BLOCK_FRAMES> inL{};
    alignas(64) std::array<double, BLOCK_FRAMES> inR{};
    std::vector<double> preDspL;
    std::vector<double> preDspR;
    auto processChainTracked = [&](double* bufL, double* bufR, size_t nFrames) {
        if (!outExecStats) {
            chain.process(bufL, bufR, nFrames);
            return;
        }
        preDspL.assign(bufL, bufL + nFrames);
        preDspR.assign(bufR, bufR + nFrames);
        chain.process(bufL, bufR, nFrames);
        outExecStats->framesProcessed += nFrames;
        auto trackSample = [&](double postVal, double preVal) {
            if (postVal == preVal) {
                return;
            }
            // All final render formats (Int16, Int24, WAV Float32, WavPack Float32) clamp output to [-1.0, 1.0].
            // Compare against the clamped output range so dsp_max_abs_diff and dsp_rms_diff_dbfs
            // reflect the actually written audio rather than unclamped intermediate headroom.
            const double clampedPost = std::isfinite(postVal) ? std::clamp(postVal, -1.0, 1.0) : 0.0;
            const double d = std::abs(clampedPost - preVal);
            if (d > 0.0) {
                ++outExecStats->dspSamplesModified;
                if (d > outExecStats->dspMaxAbsDiff) outExecStats->dspMaxAbsDiff = d;
                outExecStats->dspDiffSumSq += d * d;
            }
        };
        for (size_t k = 0; k < nFrames; ++k) {
            trackSample(bufL[k], preDspL[k]);
            trackSample(bufR[k], preDspR[k]);
        }
    };

    std::vector<double> interIn;
    std::vector<double> interOut;
    std::vector<double> resampL;
    std::vector<double> resampR;

    if (needsResample) {
        size_t maxOutFrames = static_cast<size_t>(std::ceil(BLOCK_FRAMES * (targetRate / sourceRate) + 256));
        interIn.resize(BLOCK_FRAMES * 2);
        interOut.resize(maxOutFrames * 2);
        resampL.resize(maxOutFrames);
        resampR.resize(maxOutFrames);
    }

    uint64_t totalFrames = (info.totalFrames > 0) ? static_cast<uint64_t>(info.totalFrames) : 0ULL;
    uint64_t framesProcessed = 0;

    while (!cancelFlag.load(std::memory_order_relaxed)) {
        size_t framesRead = decoder.readFrames(inL.data(), inR.data(), BLOCK_FRAMES);
        if (framesRead == 0) {
            break; // EOF reached
        }

        if (needsResample) {
            // Interleave
            for (size_t i = 0; i < framesRead; ++i) {
                interIn[i * 2]     = inL[i];
                interIn[i * 2 + 1] = inR[i];
            }

            // P0-11: Guarantee full input consumption by processing in a loop until all inDone consumed
            size_t framesConsumedTotal = 0;
            size_t maxOut = interOut.size() / 2;

            while (framesConsumedTotal < framesRead && !cancelFlag.load(std::memory_order_relaxed)) {
                size_t inDone = 0;
                size_t outDone = 0;
                const double* inPtr = interIn.data() + framesConsumedTotal * 2;
                size_t inRemaining = framesRead - framesConsumedTotal;

                bool okResample = resampler->process(inPtr, inRemaining, inDone, interOut.data(), maxOut, outDone);
                if (!okResample) {
                    outError = "SoXR resampling failed during processing";
                    writer.close();
                    return false;
                }
                framesConsumedTotal += inDone;

                if (outDone > 0) {
                    // De-interleave
                    for (size_t i = 0; i < outDone; ++i) {
                        resampL[i] = interOut[i * 2];
                        resampR[i] = interOut[i * 2 + 1];
                    }

                    // Process through Render Chain
                    processChainTracked(resampL.data(), resampR.data(), outDone);

                    // Write to WAV
                    if (!writer.writeBlock(resampL.data(), resampR.data(), outDone, settings.applyDither)) {
                        outError = "Disk write failure during rendered WAV output";
                        writer.close();
                        return false;
                    }
                }

                if (inDone == 0 && outDone == 0) {
                    break;
                }
            }
        } else {
            // Direct planar processing
            processChainTracked(inL.data(), inR.data(), framesRead);

            // Write to WAV
            if (!writer.writeBlock(inL.data(), inR.data(), framesRead, settings.applyDither)) {
                outError = "Disk write failure during rendered WAV output";
                writer.close();
                return false;
            }
        }

        framesProcessed += framesRead;
        if (totalFrames > 0) {
            outProgressFraction = static_cast<double>(framesProcessed) / static_cast<double>(totalFrames);
            if (onProgress) {
                onProgress(outProgressFraction);
            }
        }
    }

    if (cancelFlag.load(std::memory_order_relaxed)) {
        writer.close();
        return false;
    }

    const int64_t expectedFrames = (info.totalFrames > 0) ? info.totalFrames : 0;
    const uint64_t shortfallFrames =
        (expectedFrames > 0 && framesProcessed < static_cast<uint64_t>(expectedFrames))
            ? (static_cast<uint64_t>(expectedFrames) - framesProcessed)
            : 0ULL;
    if (outExecStats) {
        outExecStats->expectedFrames = expectedFrames;
        outExecStats->inputDecodedFrames = framesProcessed;
        outExecStats->shortfallFrames = shortfallFrames;
    }

    if (decoder.hasDecodeError()) {
        const QString decErrMsg = QString::fromStdString(decoder.lastError()).trimmed();
        const QString errDetail = decErrMsg.isEmpty()
            ? QStringLiteral("Unknown mid-stream decode error")
            : decErrMsg;
        if (outExecStats) {
            outExecStats->integrityFailed = true;
            outExecStats->errorCode = core::log::ErrorCode::RenderTruncatedInput;
            outExecStats->failureReason = QStringLiteral("decode_error");
        }
        writer.close();
        QFile::remove(outputFilePath);
        if (expectedFrames > 0) {
            outError = tr("Input audio decode error (Error %1): %2 (decoded %3 of %4 expected frames, shortfall %5 frames, codec '%6').")
                           .arg(core::log::ErrorCode::RenderTruncatedInput)
                           .arg(errDetail)
                           .arg(framesProcessed)
                           .arg(expectedFrames)
                           .arg(shortfallFrames)
                           .arg(integrityPolicy.codecName);
        } else {
            outError = tr("Input audio decode error (Error %1): %2 (decoded %3 frames, codec '%4').")
                           .arg(core::log::ErrorCode::RenderTruncatedInput)
                           .arg(errDetail)
                           .arg(framesProcessed)
                           .arg(integrityPolicy.codecName);
        }
        return false;
    }

    if (expectedFrames > 0 && shortfallFrames > integrityPolicy.toleranceFrames) {
        if (outExecStats) {
            outExecStats->integrityFailed = true;
            outExecStats->errorCode = core::log::ErrorCode::RenderTruncatedInput;
            outExecStats->failureReason = QStringLiteral("truncated_input");
        }
        writer.close();
        QFile::remove(outputFilePath);
        outError = tr("Input audio stream is incomplete or truncated (Error %1): decoded %2 of %3 expected frames (shortfall %4 frames exceeds %5 tolerance of %6 frames for codec '%7').")
                       .arg(core::log::ErrorCode::RenderTruncatedInput)
                       .arg(framesProcessed)
                       .arg(expectedFrames)
                       .arg(shortfallFrames)
                       .arg(integrityPolicy.codecClass)
                       .arg(integrityPolicy.toleranceFrames)
                       .arg(integrityPolicy.codecName);
        return false;
    }

    // P0-11: SoXR EOF Flush - Flush remaining delayed filter samples until empty
    if (needsResample && !cancelFlag.load(std::memory_order_relaxed)) {
        size_t outDone = 0;
        size_t maxOut = interOut.size() / 2;
        while (resampler->flush(interOut.data(), maxOut, outDone) && outDone > 0) {
            for (size_t i = 0; i < outDone; ++i) {
                resampL[i] = interOut[i * 2];
                resampR[i] = interOut[i * 2 + 1];
            }
            processChainTracked(resampL.data(), resampR.data(), outDone);
            if (!writer.writeBlock(resampL.data(), resampR.data(), outDone, settings.applyDither)) {
                outError = "Disk write failure during SoXR EOF flush";
                writer.close();
                return false;
            }
        }
    }

    if (!writer.close()) {
        outError = QString("Failed to finalize rendered WAV file '%1': %2")
                       .arg(outputFilePath, QString::fromStdString(writer.lastError()));
        QFile::remove(outputFilePath);
        core::log::LogService::instance().log(
            "Render", "WavFinalize", "Failed", outError, "FileSystem", outputFilePath,
            "{}", "", "", core::log::ErrorCode::RenderWriteFailed, 0.0);
        return false;
    }

    if (outExecStats) {
        outExecStats->usedRf64 = writer.isRf64();
    }

    // Verify written file exists and has valid audio data
    QFileInfo outFi(outputFilePath);
    const qint64 minHeaderBytes = writer.isRf64() ? WavFileWriter::kRf64HeaderBytes : WavFileWriter::kClassicHeaderBytes;
    if (!outFi.exists() || outFi.size() <= minHeaderBytes) {
        outError = "Generated WAV file is invalid or zero-length: " + outputFilePath;
        return false;
    }

    return true;
}

} // namespace desk32::engine::render
