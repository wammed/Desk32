#pragma once

#include "FFmpegAudioDecoder.hpp"
#include "core/log/LogErrorCodes.hpp"
#include "core/log/LogService.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

#include <cstdint>
#include <mutex>
#include <sys/stat.h>
#include <unordered_map>

namespace desk32::engine::decoder {

namespace detail {

struct CachedFfmpegDiagStamp {
    int64_t size = -1;
    int64_t mtimeNs = -1;
    std::string representativeMessage;
};

} // namespace detail

/// Installs the global FFmpeg av_log diagnostic -> LogService bridge (idempotent).
/// Aggregates per-decoder diagnostics into a single Log Tab record and deduplicates
/// unchanged files across probes/loads/renders to prevent log flooding.
inline void installFfmpegLogBridge() {
    static std::once_flag s_bridgeOnce;
    std::call_once(s_bridgeOnce, []() {
        FFmpegAudioDecoder::ensureFfmpegLogControlInstalled();

        static std::mutex s_cacheMutex;
        static std::unordered_map<std::string, detail::CachedFfmpegDiagStamp> s_seenFiles;

        FFmpegAudioDecoder::setDiagnosticCallback([](const FfmpegDiagnosticReport& report) {
            if (report.totalCount == 0) {
                return;
            }

            int64_t fileSize = -1;
            int64_t mtimeNs = -1;
            if (!report.filePath.empty()) {
                struct stat st{};
                if (::stat(report.filePath.c_str(), &st) == 0) {
                    fileSize = static_cast<int64_t>(st.st_size);
                    mtimeNs = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL +
                              static_cast<int64_t>(st.st_mtim.tv_nsec);
                }
            }

            {
                std::lock_guard<std::mutex> lock(s_cacheMutex);
                auto it = s_seenFiles.find(report.filePath);
                if (it != s_seenFiles.end() &&
                    it->second.size == fileSize &&
                    it->second.mtimeNs == mtimeNs &&
                    it->second.representativeMessage == report.representativeMessage) {
                    return;
                }
                if (s_seenFiles.size() >= 512) {
                    s_seenFiles.clear();
                }
                s_seenFiles[report.filePath] = detail::CachedFfmpegDiagStamp{
                    fileSize, mtimeNs, report.representativeMessage};
            }

            QJsonObject det;
            det.insert(QStringLiteral("file_path"), QString::fromStdString(report.filePath));
            det.insert(QStringLiteral("total_count"), static_cast<qint64>(report.totalCount));
            det.insert(QStringLiteral("representative_message"),
                       QString::fromStdString(report.representativeMessage));

            QJsonArray breakdown;
            for (const auto& [msg, count] : report.messageCounts) {
                QJsonObject item;
                item.insert(QStringLiteral("message"), QString::fromStdString(msg));
                item.insert(QStringLiteral("count"), static_cast<qint64>(count));
                breakdown.append(item);
            }
            det.insert(QStringLiteral("diagnostics"), breakdown);

            const QString summaryMsg =
                QStringLiteral("FFmpeg diagnostics (%1 total): %2")
                    .arg(static_cast<qulonglong>(report.totalCount))
                    .arg(QString::fromStdString(report.representativeMessage));

            desk32::core::log::LogService::instance().log(
                QStringLiteral("Decoder"),
                QStringLiteral("FfmpegDiagnostic"),
                QStringLiteral("Warning"),
                summaryMsg,
                QStringLiteral("AudioFile"),
                QString::fromStdString(report.filePath),
                QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
                QString(),
                QString(),
                desk32::core::log::ErrorCode::DecoderFfmpegDiagnostic,
                0.0);
        });
    });
}

} // namespace desk32::engine::decoder
