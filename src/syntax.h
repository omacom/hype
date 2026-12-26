#pragma once
#include <QTextDocument>
#include <QTextFormat>
#include <QVariantMap>

// The Markdown importer keeps the language on each line but drops the fence boundary.
constexpr int codeFenceIdProperty = QTextFormat::UserProperty + 1;
constexpr QLatin1Char codeFenceIdSeparator('\x1f');

// Apply colors only: preserve the Markdown document's text, fonts and layout.
void highlightCode(QTextDocument &document, const QVariantMap &palette);
