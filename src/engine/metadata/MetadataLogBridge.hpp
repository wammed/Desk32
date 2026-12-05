#pragma once

#include "TrackMetadata.hpp"
#include "core/log/LogErrorCodes.hpp"
#include "core/log/LogService.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

#include <mutex>

namespace desk32::engine::metadata {

/// Installs the global TagLib diagnostic sink -> LogService bridge (idempotent).
inline void installMetadataTagLibLogBridge() {
    static std::once_flag s_bridgeOnce;
    std::call_once(s_bridgeOnce, []() {
        MetadataReader::setDiagnosticCallback([](const TagLibDiagnosticReport& report) {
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
                QStringLiteral("TagLib diagnostics (%1 total): %2")
                    .arg(static_cast<qulonglong>(report.totalCount))
                    .arg(QString::fromStdString(report.representativeMessage));

            desk32::core::log::LogService::instance().log(
                QStringLiteral("Metadata"),
                QStringLiteral("ParseTags"),
                QStringLiteral("Warning"),
                summaryMsg,
                QStringLiteral("AudioFile"),
                QString::fromStdString(report.filePath),
                QString::fromUtf8(QJsonDocument(det).toJson(QJsonDocument::Compact)),
                QString(),
                QString(),
                desk32::core::log::ErrorCode::MetadataTagLibDiagnostic,
                0.0);
        });
    });
}

} // namespace desk32::engine::metadata
