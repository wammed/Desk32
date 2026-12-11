#pragma once

#include <QColor>
#include <QGuiApplication>
#include <QPalette>
#include <QStyleHints>

namespace desk32::core {

/// Build Desk32's dark QPalette for Qt Quick Controls and QtQuick.Dialogs fallback dialogs.
inline QPalette createDarkConsolePalette() {
  QPalette pal;

  const QColor windowBg(QStringLiteral("#10141B"));
  const QColor surfaceBg(QStringLiteral("#171D26"));   // Also used as palette.light in Quick Dialogs header/footer
  const QColor inputBg(QStringLiteral("#090C11"));
  const QColor altBg(QStringLiteral("#131820"));
  const QColor buttonBg(QStringLiteral("#222A36"));
  const QColor midlightBg(QStringLiteral("#2A3444"));
  const QColor midColor(QStringLiteral("#323E50"));
  const QColor darkRole(QStringLiteral("#586A80"));    // Border, sidebar separator, ComboBox indicator, checked button fill
  const QColor shadowColor(QStringLiteral("#05070B"));

  const QColor textFg(QStringLiteral("#DCE6F0"));
  const QColor buttonFg(QStringLiteral("#E4EDF5"));
  const QColor brightFg(QStringLiteral("#FFFFFF"));
  const QColor placeholderFg(QStringLiteral("#6C7E91"));
  const QColor disabledFg(QStringLiteral("#5E6D7E"));
  const QColor disabledBtnBg(QStringLiteral("#191F29"));

  const QColor highlightBg(QStringLiteral("#00B8D4"));
  const QColor highlightedFg(QStringLiteral("#FFFFFF"));
  const QColor accentFg(QStringLiteral("#33E3FF"));

  auto applyGroup = [&](QPalette::ColorGroup group, const QColor &fg,
                        const QColor &btnFg, const QColor &btn) {
    pal.setColor(group, QPalette::Window, windowBg);
    pal.setColor(group, QPalette::WindowText, fg);
    pal.setColor(group, QPalette::Base, inputBg);
    pal.setColor(group, QPalette::AlternateBase, altBg);
    pal.setColor(group, QPalette::ToolTipBase, surfaceBg);
    pal.setColor(group, QPalette::ToolTipText, fg);
    pal.setColor(group, QPalette::PlaceholderText, placeholderFg);
    pal.setColor(group, QPalette::Text, fg);
    pal.setColor(group, QPalette::Button, btn);
    pal.setColor(group, QPalette::ButtonText, btnFg);
    pal.setColor(group, QPalette::BrightText, brightFg);
    pal.setColor(group, QPalette::Light, surfaceBg);
    pal.setColor(group, QPalette::Midlight, midlightBg);
    pal.setColor(group, QPalette::Mid, midColor);
    pal.setColor(group, QPalette::Dark, darkRole);
    pal.setColor(group, QPalette::Shadow, shadowColor);
    pal.setColor(group, QPalette::Highlight, highlightBg);
    pal.setColor(group, QPalette::HighlightedText, highlightedFg);
    pal.setColor(group, QPalette::Accent, accentFg);
    pal.setColor(group, QPalette::Link, accentFg);
    pal.setColor(group, QPalette::LinkVisited, accentFg);
  };

  applyGroup(QPalette::Active, textFg, buttonFg, buttonBg);
  applyGroup(QPalette::Inactive, textFg, buttonFg, buttonBg);
  applyGroup(QPalette::Disabled, disabledFg, disabledFg, disabledBtnBg);

  return pal;
}

inline void applyDarkConsoleTheme(QGuiApplication &app) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
  if (QStyleHints *hints = app.styleHints()) {
    hints->setColorScheme(Qt::ColorScheme::Dark);
  }
#endif
  app.setPalette(createDarkConsolePalette());
}

} // namespace desk32::core
