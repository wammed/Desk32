#pragma once

#include "ConsoleLogControl.hpp"
#include "LogErrorCodes.hpp"
#include "LogService.hpp"

#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageLogContext>
#include <QString>
#include <QtLogging>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <string_view>

namespace desk32::core::log {

namespace detail {

inline void desk32QtMessageHandler(QtMsgType type,
                                   const QMessageLogContext& ctx,
                                   const QString& msg) {
    if (isDebugConsoleLogEnabled()) {
        const QByteArray utf8 = msg.toUtf8();
        std::fprintf(stderr, "%s\n", utf8.constData());
        std::fflush(stderr);
        if (type == QtFatalMsg) {
            std::abort();
        }
        return;
    }

    // Suppress debug and info noise completely on console and in LogService.
    if (type == QtDebugMsg || type == QtInfoMsg) {
        return;
    }

    thread_local bool t_inHandler = false;
    if (!t_inHandler) {
        struct ReentryGuard {
            bool& flag;
            explicit ReentryGuard(bool& f) noexcept : flag(f) { flag = true; }
            ~ReentryGuard() { flag = false; }
        } guard(t_inHandler);

        const std::string msgStd = msg.toStdString();
        const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count();

        // Lock-free per-thread flood suppression for repeated QML/Qt warnings (5s window).
        thread_local std::string t_lastMsg;
        thread_local int64_t t_lastMsgMs = 0;
        const bool isDuplicateBurst =
            (type == QtWarningMsg) &&
            (msgStd == t_lastMsg) &&
            (nowMs - t_lastMsgMs < 5000);

        if (!isDuplicateBurst) {
            t_lastMsg = msgStd;
            t_lastMsgMs = nowMs;

            const LogLevel lvl =
                (type == QtWarningMsg) ? LogLevel::Warning : LogLevel::Error;
            const char* typeLabel = "warning";
            if (type == QtCriticalMsg) {
                typeLabel = "critical";
            } else if (type == QtFatalMsg) {
                typeLabel = "fatal";
            }

            QJsonObject det;
            det.insert(QStringLiteral("qt_type"), QString::fromLatin1(typeLabel));
            if (ctx.category && ctx.category[0] != '\0') {
                det.insert(QStringLiteral("qt_category"), QString::fromUtf8(ctx.category));
            }
            if (ctx.file && ctx.file[0] != '\0') {
                det.insert(QStringLiteral("file"), QString::fromUtf8(ctx.file));
                det.insert(QStringLiteral("line"), ctx.line);
            }
            if (ctx.function && ctx.function[0] != '\0') {
                det.insert(QStringLiteral("function"), QString::fromUtf8(ctx.function));
            }

            const std::string category =
                (ctx.category && std::string_view(ctx.category) == "qml")
                    ? "QML"
                    : "System";
            const std::string target =
                (ctx.file && ctx.file[0] != '\0') ? std::string(ctx.file) : "QtRuntime";

            LogEvent ev = LogEvent::create(
                lvl,
                category,
                msgStd,
                QJsonDocument(det).toJson(QJsonDocument::Compact).toStdString(),
                "QtMessage",
                "System",
                target,
                ErrorCode::QtRuntimeDiagnostic);
            LogService::instance().postRealtimeLog(ev);
        }
    }

    if (type == QtFatalMsg) {
        LogService::instance().flush();
        std::abort();
    }
}

} // namespace detail

/// Installs Desk32's Qt/QML message handler (idempotent).
/// Suppresses all Qt/QML console output unless DESK32_DEBUG_LOG=1 is set.
inline void installQtConsoleSuppressionHandler() {
    static std::once_flag s_qtHandlerOnce;
    std::call_once(s_qtHandlerOnce, []() {
        if (!isDebugConsoleLogEnabled()) {
            qInstallMessageHandler(&detail::desk32QtMessageHandler);
        }
    });
}

} // namespace desk32::core::log
