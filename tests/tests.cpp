#include "apptheme.h"
#include "blocks.h"
#include "blocks_p.h"
#include "budget.h"
#include "deck.h"
#include "filedialog.h"
#include "fonts.h"
#include "images.h"
#include "renderer.h"
#include "syntax.h"
#include "templates.h"
#include "translator.h"
#include <QApplication>
#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QClipboard>
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusVirtualObject>
#include <QFile>
#include <QGlyphRun>
#include <QImage>
#include <QImageReader>
#include <QJSEngine>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMediaPlayer>
#include <QMimeData>
#include <QPainter>
#include <QPdfDocument>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItemGrabResult>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSaveFile>
#include <QScopeGuard>
#include <QScreen>
#include <QSemaphore>
#include <QSettings>
#include <QTemporaryDir>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextLayout>
#include <QTextTable>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>
#include <QVideoFrame>
#include <QVideoSink>
#include <QtConcurrentRun>
#include <QtTest>
#include <QDir>
#include <QLocale>
#include <QMap>
#include <QRegularExpression>
#include <QSet>

class TestFilePortal : public QDBusVirtualObject {
  public:
    QString method, title, selected, alternatePath;
    QVariantMap options;
    uint result = 0;
    bool respondBeforeReply = false;
    bool silent = false;
    QString introspect(const QString &) const override { return {}; }
    bool handleMessage(const QDBusMessage &message, const QDBusConnection &bus) override {
        if (message.interface() != "org.freedesktop.portal.FileChooser") return false;
        method = message.member();
        title = message.arguments().at(1).toString();
        options = qdbus_cast<QVariantMap>(message.arguments().at(2));
        QString sender = message.service().mid(1);
        sender.replace('.', '_');
        const QString path = alternatePath.isEmpty()
            ? "/org/freedesktop/portal/desktop/request/" + sender + "/" + options["handle_token"].toString()
            : alternatePath;
        auto reply = [=] { bus.send(message.createReply(QVariant::fromValue(QDBusObjectPath(path)))); };
        auto response = [=] {
            auto signal = QDBusMessage::createSignal(path, "org.freedesktop.portal.Request", "Response");
            signal.setArguments({result, QVariantMap{{"uris", QStringList{selected}}}});
            bus.send(signal);
        };
        if (silent) {
            reply();
        } else if (respondBeforeReply) {
            response();
            QTimer::singleShot(10, this, reply);
        } else {
            reply();
            QTimer::singleShot(10, this, response);
        }
        return true;
    }
};

namespace {

void writeFile(const QString &path, const QByteArray &contents) {
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(contents);
}

// The folder of the app's sources, where its catalogs live.
QString sourceFolder() {
    return QFileInfo(QFINDTESTDATA("../src/main.cpp")).absolutePath();
}

// A source file with its comments left out (their examples aren't calls)
// and its strings kept whole, so neither hides the other.
QString withoutComments(const QString &text, bool cpp) {
    QString out;
    for (qsizetype i = 0; i < text.size();) {
        const QChar c = text.at(i);
        if (text.mid(i, 2) == "//") {
            const qsizetype end = text.indexOf('\n', i);
            i = end < 0 ? text.size() : end;
        } else if (text.mid(i, 2) == "/*") {
            const qsizetype end = text.indexOf("*/", i + 2);
            i = end < 0 ? text.size() : end + 2;
        } else if (cpp && c == '"' && i > 0 && text.at(i - 1) == 'R') {
            // A raw string holds quotes of its own; it's no translation, so it's left out whole.
            const qsizetype open = text.indexOf('(', i);
            const QString close = ')' + text.mid(i + 1, open - i - 1) + '"';
            out += "\"\"";
            i = text.indexOf(close, open) + close.size();
        } else if (c == '"' || c == '\'' || c == '`') {
            qsizetype end = i + 1;
            while (end < text.size() && text.at(end) != c)
                end += text.at(end) == '\\' ? 2 : 1;
            out += text.mid(i, end + 1 - i);
            i = end + 1;
        } else {
            out += c;
            ++i;
        }
    }
    return out;
}

// A literal's text as the language reads it.
QString unescaped(const QString &literal) {
    QString out;
    for (qsizetype i = 0; i < literal.size(); ++i) {
        QChar c = literal.at(i);
        if (c == '\\' && i + 1 < literal.size()) {
            c = literal.at(++i);
            c = c == 'n' ? QChar('\n') : c == 't' ? QChar('\t') : c;
        }
        out += c;
    }
    return out;
}

// Every text the sources hand to qsTr(), tr() or QT_TR_NOOP(), and whether
// any call also passes it a count (its third argument). C++'s adjacent
// literals are one text. A call whose text isn't a literal can't be in a
// catalog, and is reported in `problems`; the sources' own
// QString tr(const char *) helpers are definitions, not calls.
QMap<QString, bool> translatables(const QString &folder, QStringList *problems) {
    static const QRegularExpression call(R"((?<!QString )\b(qsTr|tr|QT_TR_NOOP)\s*\()");
    static const QRegularExpression literal(R"(^\s*(["'])((?:\\.|(?!\1).)*)\1)",
                                            QRegularExpression::DotMatchesEverythingOption);
    QMap<QString, bool> found;
    for (const QFileInfo &info : QDir(folder).entryInfoList({"*.qml", "*.js", "*.cpp", "*.h"}, QDir::Files)) {
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const bool cpp = info.suffix() == "cpp" || info.suffix() == "h";
        const QString code = withoutComments(QString::fromUtf8(file.readAll()), cpp);
        for (auto calls = call.globalMatch(code); calls.hasNext();) {
            const auto match = calls.next();
            qsizetype at = match.capturedEnd();
            QString text;
            bool isLiteral = false;
            for (auto part = literal.match(code.mid(at)); part.hasMatch(); part = literal.match(code.mid(at))) {
                text += unescaped(part.captured(2));
                at += part.capturedEnd();
                isLiteral = true;
                if (!cpp)
                    break;
            }
            if (!isLiteral) {
                *problems << info.fileName() + ": not a literal: " + code.mid(match.capturedStart(), 60);
                continue;
            }
            // The arguments after the text, up to the call's closing parenthesis.
            int depth = 0, commas = 0;
            for (; at < code.size(); ++at) {
                const QChar c = code.at(at);
                if (c == '"' || c == '\'') {
                    for (++at; at < code.size() && code.at(at) != c; at += code.at(at) == '\\' ? 2 : 1) { }
                } else if (c == '(' || c == '[' || c == '{') {
                    ++depth;
                } else if (c == ')' || c == ']' || c == '}') {
                    if (depth-- == 0)
                        break;
                } else if (c == ',' && depth == 0) {
                    ++commas;
                }
            }
            found[text] = found.value(text) || commas >= 2;
        }
    }
    return found;
}

QJsonObject readCatalog(const QString &path, QStringList *problems) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        *problems << path + ": can't be read";
        return {};
    }
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &error);
    if (!document.isObject())
        *problems << path + ": not a JSON object: " + error.errorString();
    return document.object();
}

// The placeholders in a text, in order: %1 to %9, and the count (%n, %Ln).
QStringList placeholders(const QString &text) {
    static const QRegularExpression placeholder("%L?[1-9n]");
    QStringList found;
    for (auto it = placeholder.globalMatch(text); it.hasNext();)
        found << it.next().captured();
    found.sort();
    return found;
}

// Omarchy's 49 translations (default/i18n/locales.json), as the sync's LANGUAGES has them.
const QStringList &languageCodes() {
    static const QStringList codes{"ar", "bg", "bn", "ca", "cs", "da", "de", "el", "es-MX", "et", "fa", "fi", "fil",
                                   "fr", "ga", "he", "hi", "hr", "hu", "id", "is", "it", "ja", "ko", "lt", "lv", "ms",
                                   "nl", "no", "pl", "pt", "pt-BR", "ro", "ru", "si", "sk", "sl", "sr", "sv", "sw",
                                   "ta", "th", "tr", "uk", "ur", "uz", "vi", "zh-CN", "zh-TW"};
    return codes;
}

// What's wrong with the translations in `folder`, measured against its
// en.json: an unknown language, empty or broken translations, and plural
// forms that don't fit the language's rule. A string a catalog lacks, or one
// en.json no longer has, is work for the translation sync
// (scripts/i18n-sync.py), not a problem: the window shows the English
// meanwhile, so a change to the English never waits on 49 languages.
QStringList catalogProblems(const QString &folder) {
    const QStringList &codes = languageCodes();
    QStringList problems;
    const QJsonObject english = readCatalog(folder + "/en.json", &problems);
    for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
        const QString code = file.completeBaseName();
        if (code == "en")
            continue;
        if (!codes.contains(code)) {
            problems << file.fileName() + ": not one of Omarchy's language codes";
            continue;
        }
        const QJsonObject catalog = readCatalog(file.filePath(), &problems);

        // The categories the language's rule reaches, and "other" always.
        QSet<QString> categories{"other", Translator::pluralCategory(code, 1000000)};
        for (long long n = 0; n <= 1000; ++n)
            categories << Translator::pluralCategory(code, n);

        for (auto it = english.begin(); it != english.end(); ++it) {
            const QJsonValue translated = catalog.value(it.key());
            const QString where = code + ": " + it.key() + ": ";
            if (translated.isUndefined())
                continue;
            if (it.value().isString()) {
                if (!translated.isString() || translated.toString().trimmed().isEmpty())
                    problems << where + "needs a translation";
                else if (placeholders(translated.toString()) != placeholders(it.key()))
                    problems << where + "has other placeholders than the English";
                continue;
            }
            const QJsonObject forms = translated.toObject();
            const QStringList given = forms.keys();
            if (!translated.isObject() || QSet<QString>(given.begin(), given.end()) != categories) {
                QStringList wanted(categories.begin(), categories.end());
                wanted.sort();
                problems << where + "needs exactly the plural forms " + wanted.join(", ");
                continue;
            }
            // Every form says every placeholder; one that isn't "other" may
            // say the number in words instead of the count.
            const QStringList all = placeholders(it.value().toObject().value("other").toString());
            const QSet<QString> needed(all.begin(), all.end());
            QSet<QString> fixed = needed;
            fixed.remove("%n");
            fixed.remove("%Ln");
            for (auto form = forms.begin(); form != forms.end(); ++form) {
                const QStringList has = placeholders(form.value().toString());
                const QSet<QString> present(has.begin(), has.end());
                if (form.value().toString().trimmed().isEmpty())
                    problems << where + form.key() + " needs a translation";
                else if (!(form.key() == "other" ? present == needed : present.contains(fixed) && needed.contains(present)))
                    problems << where + form.key() + " has other placeholders than the English";
            }
        }
    }
    return problems;
}

// A Translator sets the application's default locale and layout direction, so a test that makes one puts both back.
struct LanguageGuard {
    QLocale locale;
    Qt::LayoutDirection direction = QGuiApplication::layoutDirection();
    ~LanguageGuard() {
        QLocale::setDefault(locale);
        QGuiApplication::setLayoutDirection(direction);
    }
};

}

class HypeTests : public QObject {
    Q_OBJECT
    QTemporaryDir settingsDirectory;
    // PDF pictures are JPEG, which may move a flat colour by a level or two.
static bool nearColor(const QColor &got, const QColor &want, int tolerance = 8) {
    return qAbs(got.red() - want.red()) <= tolerance && qAbs(got.green() - want.green()) <= tolerance &&
           qAbs(got.blue() - want.blue()) <= tolerance;
}
static QImage renderSlide(const Deck &deck, int index, QString *warning = nullptr) {
    QImage image(1920, 1080, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    paintSlide(&painter, image.rect(), deck.slide(index), deck.baseDir(), deck.slidePalette(index),
               warning);
    painter.end();
    return image;
}
static void write(const QString &path, const QString &content) {
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(content.toUtf8());
    }
    // Builds original/ with nested, hidden, unreferenced, and poster-cache media.
    static QString nestedMediaDeck(const QTemporaryDir &tmp) {
        const QString original = tmp.filePath("original");
        for (const char *directory : {"images/nested", "images/posters", "images/.private",
                                      "images/unused", "videos/clips"})
            QDir().mkpath(original + "/" + directory);
        QImage image(8, 8, QImage::Format_RGB32);
        image.fill(Qt::red);
        image.save(original + "/images/nested/photo.png");
        image.fill(Qt::blue);
        image.save(original + "/images/posters/.cover.png");
        image.fill(Qt::yellow);
        image.save(original + "/images/.private/logo.png");
        write(original + "/videos/clips/talk.mp4", "video");
        write(original + "/images/unused/extra.txt", "extra");
        write(original + "/images/.hype-poster-0123456789abcdef.jpg", "cache");
        write(original + "/talk.md",
              "![](images/nested/photo.png)\n\n---\n\n"
              "![poster=\"images/posters/.cover.png\"](videos/clips/talk.mp4)\n\n---\n\n"
              "![](images/.private/logo.png)\n\n---\n\n![](images/gone.png)\n");
        return original;
    }
  private slots:
    void initTestCase() {
        QVERIFY(settingsDirectory.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDirectory.path());
        // New decks take the desktop's theme, so keep this machine's theme out of the tests.
        qputenv("XDG_STATE_HOME", settingsDirectory.path().toUtf8());
    }
    void portalFileDialogs() {
        if (!qEnvironmentVariableIsSet("HYPE_PORTAL_TESTS"))
            QSKIP("Run with HYPE_PORTAL_TESTS=1 under dbus-run-session");
        auto bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, "test-file-portal");
        QVERIFY(bus.registerService("org.freedesktop.portal.Desktop"));
        TestFilePortal portal;
        QVERIFY(bus.registerVirtualObject("/org/freedesktop/portal/desktop", &portal));
        const auto cleanup = qScopeGuard([&] {
            bus.unregisterObject("/org/freedesktop/portal/desktop");
            bus.unregisterService("org.freedesktop.portal.Desktop");
        });
        QString error;
        const QString selected = "/tmp/Slides with spaces/æ.md";
        portal.selected = QUrl::fromLocalFile(selected).toString();
        QCOMPARE(FileDialog::choose(false, "/tmp", "Markdown", {"*.md"}, &error), selected);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(portal.method, "OpenFile");
        QCOMPARE(portal.title, "Open File");
        QCOMPARE(portal.options["current_folder"].toByteArray(), QByteArray("/tmp\0", 5));
        QCOMPARE(portal.options["modal"].toBool(), true);
        const QDBusArgument filters = portal.options["filters"].value<QDBusArgument>();
        QCOMPARE(filters.currentSignature(), "a(sa(us))");
        QString label, pattern;
        uint type;
        filters.beginArray(); filters.beginStructure(); filters >> label;
        filters.beginArray(); filters.beginStructure(); filters >> type >> pattern;
        filters.endStructure(); filters.endArray(); filters.endStructure(); filters.endArray();
        QCOMPARE(label, "Markdown"); QCOMPARE(type, 0u); QCOMPARE(pattern, "*.md");

        portal.alternatePath = "/org/freedesktop/portal/desktop/request/legacy";
        QCOMPARE(FileDialog::choose(true, selected, "Markdown", {"*.md"}, &error), selected);
        QCOMPARE(portal.method, "SaveFile");
        QCOMPARE(portal.title, "Save File");
        QCOMPARE(portal.options["current_name"].toString(), "æ.md");
        QVERIFY2(error.isEmpty(), qPrintable(error));

        portal.alternatePath.clear();
        portal.respondBeforeReply = true;
        portal.result = 1;
        QVERIFY(FileDialog::choose(false, "/tmp", "Media", {"*.png", "*.mp4"}, &error).isEmpty());
        QVERIFY(error.isEmpty()); // Cancellation is not an error.
        portal.result = 0;
        portal.selected = "https://example.org/image.png";
        QVERIFY(FileDialog::choose(false, "/tmp", "Media", {"*.png"}, &error).isEmpty());
        QCOMPARE(error, "Choose a local file.");
        portal.result = 2;
        QVERIFY(FileDialog::choose(false, "/tmp", "Media", {"*.png"}, &error).isEmpty());
        QVERIFY(!error.isEmpty());

        // A portal that exits without answering releases the app with an error.
        portal.silent = true;
        QTimer::singleShot(100, [&] { bus.unregisterService("org.freedesktop.portal.Desktop"); });
        QVERIFY(FileDialog::choose(false, "/tmp", "Media", {"*.png"}, &error).isEmpty());
        QCOMPARE(error, "The desktop file chooser closed without answering.");

        // So does one replaced by another process, which takes the name over directly.
        QVERIFY(bus.interface()->registerService("org.freedesktop.portal.Desktop",
            QDBusConnectionInterface::DontQueueService, QDBusConnectionInterface::AllowReplacement).value()
            == QDBusConnectionInterface::ServiceRegistered);
        auto replacement = QDBusConnection::connectToBus(QDBusConnection::SessionBus, "test-file-portal-replacement");
        const auto disconnect = qScopeGuard([] { QDBusConnection::disconnectFromBus("test-file-portal-replacement"); });
        QTimer::singleShot(100, [&] {
            replacement.interface()->registerService("org.freedesktop.portal.Desktop",
                QDBusConnectionInterface::ReplaceExistingService, QDBusConnectionInterface::AllowReplacement);
        });
        QVERIFY(FileDialog::choose(false, "/tmp", "Media", {"*.png"}, &error).isEmpty());
        QCOMPARE(error, "The desktop file chooser closed without answering.");
    }
    void speakerNotesIgnoreDirectivesAndCode() {
        Deck deck;
        deck.editSlide("<!-- First note -->\n\n<!-- hype: background=\"#112233\" -->\n\n# Title\n\n"
                       "```html\n<!-- Shown as code, not a note -->\n```\n\n<!-- Second\nline -->");
        QCOMPARE(deck.speakerNotes(), QString("First note\n\nSecond\nline"));
        deck.editSlide("# Title\n<!-- Hype makes Markdown presentations. -->");
        QCOMPARE(deck.speakerNotes(), QString("Hype makes Markdown presentations."));
    }
    void readsThemeColorFormats() {
        QTemporaryDir files;
        QVERIFY(QDir().mkpath(files.filePath("theme")));
        const QStringList values{"#224488",
                                 "'#224488'",
                                 "\"#224488\"",
                                 "#224488 # secondary-400",
                                 "'#224488' # secondary-400",
                                 "\"#224488\" # secondary-400",
                                 "'#224488'# secondary-400",
                                 "\"#224488\"# secondary-400"};
        for (const auto &value : values) {
            write(files.filePath("theme/colors.toml"), "accent = " + value + '\n');
            AppTheme theme(files.path());
            QVERIFY2(theme.colors().value("accent").value<QColor>() == QColor("#224488"),
                     qPrintable(value));
        }
        // An incomplete string or a note inside a quoted value is not a hex color.
        for (const auto &value : {QString("'#224488"), QString("\"#224488"),
                                  QString("\"#224488# note\""), QString("#224488ff")}) {
            write(files.filePath("theme/colors.toml"), "accent = " + value + '\n');
            AppTheme theme(files.path());
            QVERIFY2(theme.colors().value("accent").value<QColor>() != QColor("#224488"),
                     qPrintable(value));
        }
    }
    void slidesReadThemeColorFormats() {
        QTemporaryDir omarchy;
        const bool wasSet = qEnvironmentVariableIsSet("OMARCHY_PATH");
        const QByteArray previous = qgetenv("OMARCHY_PATH");
        const auto restore = qScopeGuard([&] {
            if (wasSet) qputenv("OMARCHY_PATH", previous);
            else qunsetenv("OMARCHY_PATH");
        });
        qputenv("OMARCHY_PATH", omarchy.path().toUtf8());
        QVERIFY(QDir().mkpath(omarchy.filePath("themes/hype-formats")));
        write(omarchy.filePath("themes/hype-formats/colors.toml"),
              "background = #101020\nforeground = '#eeeeee' # note\naccent = \"#7788ff\"\n");
        Deck named;
        named.editSource("---\ntheme: hype-formats\n---\n\n# One\n");
        QCOMPARE(named.background(), QColor("#101020"));
        QCOMPARE(named.foreground(), QColor("#eeeeee"));
        Deck chosen;
        chosen.chooseTheme("hype-formats");
        QVERIFY(chosen.source().contains("color_background: \"#101020\""));
        QVERIFY(chosen.source().contains("color_foreground: \"#eeeeee\""));
        QCOMPARE(chosen.accent(), QColor("#7788ff"));
        // A new presentation starts in the desktop's current theme.
        const QByteArray previousState = qgetenv("XDG_STATE_HOME");
        const auto restoreState = qScopeGuard([&] {
            if (previousState.isNull()) qunsetenv("XDG_STATE_HOME");
            else qputenv("XDG_STATE_HOME", previousState);
        });
        qputenv("XDG_STATE_HOME", omarchy.path().toUtf8());
        QVERIFY(QDir().mkpath(omarchy.filePath("omarchy/current")));
        write(omarchy.filePath("omarchy/current/theme.name"), "hype-formats\n");
        Deck fresh;
        QCOMPARE(fresh.themeName(), QString("hype-formats"));
        QVERIFY(fresh.source().contains("color_background: \"#101020\""));
        // A theme installed while Hype is open is found for the next new deck.
        QVERIFY(QDir().mkpath(omarchy.filePath("themes/hype-later")));
        write(omarchy.filePath("themes/hype-later/colors.toml"), "background = #203040\n");
        write(omarchy.filePath("omarchy/current/theme.name"), "hype-later\n");
        QSignalSpy themes(&fresh, &Deck::themesChanged);
        fresh.newDeck();
        QCOMPARE(themes.count(), 1);
        QVERIFY(fresh.themeNames().contains("hype-later"));
        QCOMPARE(fresh.themeName(), QString("hype-later"));
        QCOMPARE(fresh.background(), QColor("#203040"));
    }
    void followsDesktopTheme() {
        QTemporaryDir files;
        const QString current = files.path() + "/current";
        const QString dark = files.path() + "/dark";
        const QString light = files.path() + "/light";
        QVERIFY(QDir().mkpath(current));
        QVERIFY(QDir().mkpath(dark));
        QVERIFY(QDir().mkpath(light));
        write(dark + "/colors.toml", "background = '#101020'\nforeground = '#eeeeee'\naccent = '#7788ff'\n");
        write(light + "/colors.toml", "background = '#ffffff'\nforeground = '#111111'\n"
                                      "accent = #224488 # secondary-400\n");
        write(light + "/hyprland.lua", "hl.config({\n  decoration = {\n    rounding = 6,\n    -- rounding = 12,\n  },\n})\n");
        QVERIFY(QFile::link(dark, current + "/theme"));
        AppTheme theme(current);
        QCOMPARE(theme.rounding(), 0);
        QCOMPARE(theme.colors().value("windowBorder").value<QColor>(), QColor("#7788ff"));
        Deck deck;
        const QString source = deck.source();
        const auto palette = deck.palette();
        QCOMPARE(theme.colors().value("background").value<QColor>(), QColor("#101020"));
        QVERIFY(QFile::remove(current + "/theme"));
        QVERIFY(QFile::link(light, current + "/theme"));
        QTRY_COMPARE(theme.colors().value("background").value<QColor>(), QColor("#ffffff"));
        QCOMPARE(theme.colors().value("foreground").value<QColor>(), QColor("#111111"));
        QCOMPARE(theme.rounding(), 6);
        QCOMPARE(theme.colors().value("accentText").value<QColor>(), QColor("#ffffff"));
        // Atomic file replacement must work repeatedly after a theme switch.
        for (const auto &color : {"#112233", "#334455"}) {
            QSaveFile file(light + "/colors.toml");
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write(QByteArray("background = '") + color + "'\n");
            QVERIFY(file.commit());
            QTRY_COMPARE(theme.colors().value("background").value<QColor>(), QColor(color));
        }
        QCOMPARE(deck.source(), source);
        QCOMPARE(deck.palette(), palette);
    }
    void presentationSize() {
        QTemporaryDir files;
        QVERIFY(QDir().mkpath(files.path() + "/images"));
        write(files.path() + "/images/picture.png", "image bytes");
        const QString source = "# Héllo\n---\n![](picture.png)\n---\n![](picture.png)\n---\n![](missing.png)\n";
        write(files.path() + "/talk.md", source);
        Deck deck;
        QVERIFY(deck.loadPath(files.path() + "/talk.md"));
        QCOMPARE(deck.totalBytes(), source.toUtf8().size() + qint64(11));
        deck.select(1);
        QCOMPARE(deck.totalBytes(), source.toUtf8().size() + qint64(11));
        deck.editSource("# Text only\n");
        QCOMPARE(deck.totalBytes(), qint64(12));
        QVERIFY(!deck.sizeLabel().isEmpty());
    }
    void remembersPresentationDirectory() {
        QTemporaryDir files;
        const QString opened = files.path() + "/opened";
        const QString saved = files.path() + "/saved";
        QVERIFY(QDir().mkpath(opened));
        QVERIFY(QDir().mkpath(saved));
        write(opened + "/talk.md", "# Hello\n");
        Deck first;
        QVERIFY(first.loadPath(opened + "/talk.md"));
        Deck next;
        QCOMPARE(next.dialogDirectory(), opened);
        QVERIFY(first.savePath(saved + "/copy.md"));
        QCOMPARE(next.dialogDirectory(), saved);
        QVERIFY(!first.loadPath(files.path() + "/missing/talk.md"));
        QVERIFY(!first.savePath(files.path() + "/missing/copy.md"));
        QCOMPARE(next.dialogDirectory(), saved);
        QSettings persisted(QSettings::IniFormat, QSettings::UserScope, "hype", "hype");
        QCOMPARE(persisted.value("files/lastDirectory").toString(), saved);
        QVERIFY(QFile::exists(persisted.fileName()));
        QVERIFY(QDir(saved).removeRecursively());
        QVERIFY(next.dialogDirectory() != saved);
        QVERIFY(QDir(next.dialogDirectory()).exists());
    }
    void reopensLastPresentation() {
        QSettings settings(QSettings::IniFormat, QSettings::UserScope, "hype", "hype");
        settings.remove("files/lastPresentation");
        Deck first;
        const QString initial = first.source();
        QVERIFY(!first.reopenLastPresentation());
        QCOMPARE(first.source(), initial);

        QTemporaryDir files;
        const QString original = files.path() + "/original.md";
        const QString copy = files.path() + "/saved copy.md";
        write(original, "# Last presentation\n");
        QVERIFY(first.loadPath(original));
        Deck reopened;
        QVERIFY(reopened.reopenLastPresentation());
        QCOMPARE(reopened.path(), original);
        QCOMPARE(reopened.source(), first.source());
        QVERIFY(!reopened.dirty());

        first.editSlide("# Saved copy\n");
        QVERIFY(first.savePath(copy));
        QVERIFY(!first.loadPath(files.path() + "/missing.md"));
        QVERIFY(!first.savePath(files.path() + "/missing/copy.md"));
        Deck saved;
        QVERIFY(saved.reopenLastPresentation());
        QCOMPARE(saved.path(), copy);
        QCOMPARE(saved.source(), first.source());

        QVERIFY(QFile::remove(copy));
        Deck missing;
        QVERIFY(!missing.reopenLastPresentation());
        QVERIFY(missing.path().isEmpty());
        QCOMPARE(missing.source(), initial);
    }
    void incompleteSlideCodeKeepsFollowingSlides() {
        QTemporaryDir files;
        const QString path = files.path() + "/presentation.md";
        const QString tail = "---\n# Keep this slide\n---\n# And this one\n";
        write(path, "# Start\n---\n# Code goes here\n" + tail);
        Deck deck;
        QVERIFY(deck.loadPath(path));
        deck.select(1);
        deck.editSlide("```rust");
        QVERIFY(deck.source().endsWith(tail));
        deck.editSlide("```rust\nfn main() {}");
        QVERIFY2(deck.source().endsWith(tail), "Editing an unfinished code fence deleted the rest of the presentation");
        QCOMPARE(deck.count(), 4);
        QVERIFY(!deck.savePath(path));
        QFile unchanged(path);
        QVERIFY(unchanged.open(QIODevice::ReadOnly));
        QCOMPARE(unchanged.readAll(), ("# Start\n---\n# Code goes here\n" + tail).toUtf8());
        deck.undo();
        QCOMPARE(deck.count(), 4);
        deck.redo();
        QCOMPARE(deck.count(), 4);
        deck.editSlide("```rust\nfn main() {}\n```");
        QCOMPARE(deck.count(), 4);
        QVERIFY(deck.source().endsWith(tail));
        QVERIFY(deck.savePath(path));
        Deck reopened;
        QVERIFY(reopened.loadPath(path));
        QCOMPARE(reopened.count(), 4);
        QVERIFY(reopened.source().endsWith(tail));
    }
    void slideBoundariesSurviveIncompleteEdits() {
        Deck deck;
        const QString tail = "# Following code\n```ruby\nputs :hello\n```\n";
        deck.editSource("# Start\n---\n```rust\nfn main() {}\n```\n---\n" + tail + "---\n# Last\n");
        deck.select(1);
        deck.editSlide("```rust\nfn main() {}\n``"); // Delete one closing backtick.
        QCOMPARE(deck.count(), 4);
        QCOMPARE(deck.slide(2), tail);
        deck.select(2);
        deck.editSlide(tail + "A caption");
        QCOMPARE(deck.count(), 4);
        QCOMPARE(deck.slide(3), "# Last\n");
        deck.undo();
        QCOMPARE(deck.slide(2), tail);
        deck.select(1);
        deck.duplicateSlide();
        QCOMPARE(deck.count(), 5);
        QCOMPARE(deck.slide(3).trimmed(), tail.trimmed());
        deck.undo();
        QCOMPARE(deck.count(), 4);
        deck.chooseFont("Monospace");
        deck.editSlide("~~~rust\nfn main() {}\n~~~");
        QCOMPARE(deck.count(), 4);
        QCOMPARE(deck.slide(2), tail);
        QCOMPARE(deck.slide(3), "# Last\n");
        QCOMPARE(parseDeck(deck.source()).slides.size(), 4);
        // Source offsets count UTF-16 positions, not bytes; preserve CRLF tails.
        deck.editSource("# 🍎\r\n---\r\n# Code\r\n---\r\n# café\r\n");
        deck.select(1);
        for (const QString &draft : {QString("~~~"), QString("~~~rust\nfn main() {}"),
                                     QString("~~~rust\nfn main() {}\n~~~")}) {
            deck.editSlide(draft);
            QCOMPARE(deck.count(), 3);
            QCOMPARE(deck.slide(2), "# café\r\n");
        }
    }
    void savedVersionsAreRecoverable() {
        QTemporaryDir files;
        const QString path = files.path() + "/talk.md";
        write(path, "# Original\n");
        Deck deck;
        QVERIFY(deck.loadPath(path));
        deck.editSlide("# Updated");
        QVERIFY(deck.savePath(path));
        QDir backups(files.path() + "/.hype-backups");
        auto names = backups.entryList(QDir::Files);
        QCOMPARE(names.size(), 1);
        QFile backup(backups.filePath(names.first()));
        QVERIFY(backup.open(QIODevice::ReadOnly));
        QCOMPARE(backup.readAll(), QByteArray("# Original\n"));
        QVERIFY(deck.savePath(path));
        QCOMPARE(backups.entryList(QDir::Files).size(), 1); // Unchanged saves don't churn history.
        for (int i = 0; i < 22; ++i) {
            deck.editSlide("# Revision " + QString::number(i));
            QVERIFY(deck.savePath(path));
        }
        QCOMPARE(backups.entryList(QDir::Files).size(), 23);
        const QString blocked = files.path() + "/blocked";
        QVERIFY(QDir().mkpath(blocked));
        write(blocked + "/talk.md", "# Keep me\n");
        write(blocked + "/.hype-backups", "A file blocks backup creation");
        QVERIFY(deck.loadPath(blocked + "/talk.md"));
        deck.editSlide("# Replacement");
        QVERIFY(!deck.savePath(deck.path()));
        QFile original(deck.path());
        QVERIFY(original.open(QIODevice::ReadOnly));
        QCOMPARE(original.readAll(), QByteArray("# Keep me\n"));
        QVERIFY(deck.dirty());
    }
    void autosaveAndVersionHistory() {
        QTemporaryDir files;
        const QString path = files.filePath("talk.md"), recovery = files.filePath("recovery");
        write(path, "# Original\n---\n# Last\n");
        Deck deck;
        QVERIFY(deck.loadPath(path));
        deck.enableAutosave(recovery);
        QCOMPARE(deck.recoveryVersions().size(), 1);
        const auto original = deck.recoveryVersions().first().toMap()["name"].toString();
        deck.editSlide("# Autosaved");
        QTRY_VERIFY_WITH_TIMEOUT(!deck.dirty(), 2500);
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(QString::fromUtf8(file.readAll()), deck.source());
        QVERIFY(deck.recoveryVersions().size() >= 2);
        const QString autosaved = deck.source();
        QVERIFY(deck.restoreVersion(original));
        QCOMPARE(deck.slideText(), "# Original");
        QVERIFY(!deck.dirty());
        bool keptCurrent = false;
        for (const auto &entry : deck.recoveryVersions()) {
            QVERIFY(deck.restoreVersion(entry.toMap()["name"].toString()));
            if (deck.source() == autosaved) keptCurrent = true;
        }
        QVERIFY(keptCurrent);
        QVERIFY(!deck.restoreVersion("../../outside.json"));
    }
    void continuousTypingStillAutosaves() {
        QTemporaryDir files;
        const QString path = files.filePath("talk.md");
        write(path, "# Original\n");
        Deck deck;
        QVERIFY(deck.loadPath(path));
        deck.enableAutosave(files.filePath("recovery"));
        QTimer typing;
        int revision = 0;
        connect(&typing, &QTimer::timeout, &deck, [&] { deck.editSlide("# Revision " + QString::number(++revision)); });
        typing.start(100);
        auto contents = [&] { QFile f(path); if (!f.open(QIODevice::ReadOnly)) return QByteArray(); return f.readAll(); };
        QTRY_VERIFY_WITH_TIMEOUT(contents().contains("Revision"), 6500);
        typing.stop();
        QVERIFY(revision > 10);
        QVERIFY(deck.flushAutosave());
        QCOMPARE(QString::fromUtf8(contents()), deck.source());
    }
    void recoversIncompleteDraftAndSlideBoundaries() {
        QTemporaryDir files;
        const QString path = files.filePath("talk.md"), recovery = files.filePath("recovery");
        const QString original = "# First\n---\n# Middle\n---\n```ruby\nputs 1\n```\n---\n# Last\n";
        write(path, original);
        QString draft;
        {
            Deck deck;
            QVERIFY(deck.loadPath(path));
            deck.enableAutosave(recovery);
            deck.select(1);
            deck.editSlide("```rust\nfn main() {}");
            draft = deck.source();
            QVERIFY(deck.flushAutosave());
            QVERIFY(deck.dirty());
            QFile file(path); QVERIFY(file.open(QIODevice::ReadOnly));
            QCOMPARE(QString::fromUtf8(file.readAll()), original);
        } // No graceful close/save: simulate reopening after the process disappeared.
        Deck restored;
        QVERIFY(restored.loadPath(path));
        restored.enableAutosave(recovery);
        QCOMPARE(restored.source(), draft);
        QCOMPARE(restored.count(), 4);
        QCOMPARE(restored.selected(), 1);
        QVERIFY(restored.dirty());
        restored.editSlide("```rust\nfn main() {}\n```");
        QVERIFY(restored.flushAutosave());
        QVERIFY(!restored.dirty());
        QCOMPARE(restored.count(), 4);
        QCOMPARE(restored.slide(3).trimmed(), "# Last");
        Deck reopened;
        QVERIFY(reopened.loadPath(path));
        QCOMPARE(reopened.count(), 4);
    }
    void recoveryRespectsExternalChanges() {
        QTemporaryDir files;
        const QString path = files.filePath("talk.md"), recovery = files.filePath("recovery");
        write(path, "# Original\n");
        {
            Deck deck;
            QVERIFY(deck.loadPath(path));
            deck.enableAutosave(recovery);
            deck.editSlide("```rust\nunfinished");
            QVERIFY(deck.flushAutosave());
        }
        write(path, "# External edit\n");
        Deck recovered;
        QVERIFY(recovered.loadPath(path));
        recovered.enableAutosave(recovery);
        QVERIFY(recovered.slideText().contains("unfinished"));
        recovered.editSlide("# Recovered and finished");
        QVERIFY(recovered.flushAutosave());
        QFile file(path); QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArray("# External edit\n"));
        QVERIFY(recovered.dirty());
        {
            Deck again;
            QVERIFY(again.loadPath(path)); again.enableAutosave(recovery);
            QVERIFY(again.flushAutosave());
            QFile disk(path); QVERIFY(disk.open(QIODevice::ReadOnly));
            QCOMPARE(disk.readAll(), QByteArray("# External edit\n"));
            QVERIFY(again.dirty());
        }
        // A clean checkpoint must not replace legitimate external edits.
        const QString clean = files.filePath("clean.md");
        write(clean, "# Before\n");
        { Deck deck; QVERIFY(deck.loadPath(clean)); deck.enableAutosave(recovery); }
        write(clean, "# After\n");
        Deck external;
        QVERIFY(external.loadPath(clean)); external.enableAutosave(recovery);
        QCOMPARE(external.slideText(), "# After");
        QVERIFY(!external.dirty());
    }
    void externalEditsKeepTheCurrentSlide() {
        QTemporaryDir files;
        const QString path = files.filePath("talk.md");
        write(path, "# One\n\n---\n\n# Two\n\n---\n\n# Three\n");
        Deck deck;
        QVERIFY(deck.loadPath(path));
        deck.select(1);
        // The slide being viewed changes under the viewer.
        write(path, "# One\n\n---\n\n# Two, revised\n\n---\n\n# Three\n");
        QTRY_COMPARE(deck.slideText(), "# Two, revised");
        QCOMPARE(deck.selected(), 1);
        QVERIFY(!deck.dirty());
        // A slide added earlier moves it; the selection follows.
        write(path, "# Zero\n\n---\n\n# One\n\n---\n\n# Two, revised\n\n---\n\n# Three\n");
        QTRY_COMPARE(deck.count(), 4);
        QCOMPARE(deck.selected(), 2);
        QCOMPARE(deck.slideText(), "# Two, revised");
        // Writers that replace the file, or remove it first, are still followed.
        write(path + ".new", "# Zero\n\n---\n\n# One\n\n---\n\n# Two, again\n\n---\n\n# Three\n");
        QVERIFY(QFile::remove(path));
        QTest::qWait(150);
        QVERIFY(QFile::rename(path + ".new", path));
        QTRY_COMPARE(deck.slideText(), "# Two, again");
        write(path, "# Zero\n\n---\n\n# One\n\n---\n\n# Two, finally\n");
        QTRY_COMPARE(deck.slideText(), "# Two, finally");
        QVERIFY(!deck.dirty());
        deck.undo();
        QCOMPARE(deck.slideText(), "# Two, again");
        // Moved and reworded at once: the closest slide among the changed ones.
        deck.redo();
        write(path, "# New\n\n---\n\n# Zero\n\n---\n\n# One\n\n---\n\n# Two, at last\n\n---\n\n# Coda\n");
        QTRY_COMPARE(deck.slideText(), "# Two, at last");
        QCOMPARE(deck.selected(), 3);
        // Its removal leaves the slide that took its place.
        write(path, "# New\n\n---\n\n# Zero\n\n---\n\n# One\n\n---\n\n# Coda\n");
        QTRY_COMPARE(deck.count(), 4);
        QCOMPARE(deck.slideText(), "# Coda");
        // Unsaved work in the editor is never replaced.
        deck.editSlide("# Mine");
        write(path, "# Theirs\n");
        QTRY_VERIFY(deck.status().contains("Changed on disk"));
        QCOMPARE(deck.slideText(), "# Mine");
    }
    void recoversUntitledAndRefusesUnbackedAutosave() {
        QTemporaryDir files;
        const QString recovery = files.filePath("recovery");
        { Deck draft; draft.enableAutosave(recovery); draft.editSlide("# Unsaved idea"); QVERIFY(draft.flushAutosave()); }
        Deck recovered;
        QVERIFY(!recovered.reopenLastPresentation());
        recovered.enableAutosave(recovery);
        QCOMPARE(recovered.slideText(), "# Unsaved idea");
        QVERIFY(recovered.path().isEmpty());
        QVERIFY(recovered.savePath(files.filePath("named.md")));
        Deck blank; blank.enableAutosave(recovery);
        QVERIFY(blank.slideText() != "# Unsaved idea"); // Save As retires the old unnamed draft.
        const QString path = files.filePath("talk.md");
        write(path, "# Keep me\n");
        write(files.filePath("blocked"), "Not a directory");
        Deck blocked;
        QVERIFY(blocked.loadPath(path)); blocked.enableAutosave(files.filePath("blocked"));
        blocked.editSlide("# New draft");
        QVERIFY(!blocked.flushAutosave());
        QFile file(path); QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArray("# Keep me\n"));
        QVERIFY(blocked.dirty());
    }
    void recoversMissingFileAndDamagedLatestSnapshot() {
        QTemporaryDir files;
        const QString path = files.filePath("talk.md"), recovery = files.filePath("recovery");
        write(path, "# Original\n");
        {
            Deck deck;
            QVERIFY(deck.loadPath(path)); deck.enableAutosave(recovery);
            deck.editSlide("# Latest work"); QVERIFY(deck.flushAutosave());
        }
        QDir root(recovery);
        const auto folders = root.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        QCOMPARE(folders.size(), 1);
        write(root.filePath(folders.first() + "/latest.json"), "{broken");
        QVERIFY(QFile::remove(path));
        Deck restored;
        QVERIFY(!restored.reopenLastPresentation());
        restored.enableAutosave(recovery);
        QCOMPARE(restored.path(), path);
        QCOMPARE(restored.slideText(), "# Latest work");
        QVERIFY(restored.dirty());
        QVERIFY(restored.flushAutosave());
        QVERIFY(!QFile::exists(path)); // Missing/externally changed files aren't silently replaced.
        QVERIFY(restored.savePath(files.filePath("restored.md")));
        QVERIFY(!restored.dirty());
    }
    void recoveryHandlesTerminalSeparatorAndNewDeck() {
        QTemporaryDir files;
        const QString recovery = files.filePath("recovery");
        {
            Deck deck; deck.enableAutosave(recovery);
            deck.editSource("# No final newline\n---");
            QVERIFY(deck.flushAutosave());
        }
        const QDir root(recovery);
        const auto folders = root.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        QCOMPARE(folders.size(), 1);
        QVERIFY(QFile::remove(root.filePath(folders.first() + "/latest.json")));
        Deck restored; restored.enableAutosave(recovery);
        QCOMPARE(restored.source(), "# No final newline\n---");
        QCOMPARE(restored.count(), 2);
        QVERIFY(restored.status() != "Could not read the recovery draft. Earlier versions are available in History.");
        restored.newDeck();
        const QString blank = restored.source();
        restored.undo();
        QCOMPARE(restored.source(), blank); // Undo never crosses into another presentation.
        Deck latest; latest.enableAutosave(recovery);
        QCOMPARE(latest.source(), blank);
        QVERIFY(latest.recoveryVersions().size() >= 3); // Previous untitled work is still recoverable.
    }
    void historyPopupProtectsSlides() {
        if (qEnvironmentVariable("HYPE_GUI_TESTS") == "0") QSKIP("HYPE_GUI_TESTS=0 skips the window-level tests");
        QTemporaryDir files;
        Deck deck; deck.editSource("# First\n---\n# Last\n");
        deck.enableAutosave(files.filePath("recovery"));
        QQuickStyle::setStyle("Basic");
        qmlRegisterType<SlideItem>("Hype", 1, 0, "SlideCanvas");
        qmlRegisterType<AppTheme>("Hype", 1, 0, "AppTheme");
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("deck", &deck);
        engine.addImageProvider("slides", new Thumbnails(&deck));
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        auto history = window->findChild<QObject *>("historyDialog");
        QVERIFY(history);
        QVERIFY(QMetaObject::invokeMethod(history, "open"));
        QTRY_VERIFY(history->property("visible").toBool());
        QTRY_VERIFY(window->property("popupOpen").toBool());
        const QString source = deck.source();
        QTest::keyClick(window, Qt::Key_Delete);
        QTest::keyClick(window, Qt::Key_D, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_End);
        QCOMPARE(deck.source(), source);
        QCOMPARE(deck.selected(), 0);
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!history->property("visible").toBool());
        window->setProperty("allowClose", true);
        window->close();
    }
    void presenterScreensAndCloseWhilePresenting() {
        if (qEnvironmentVariable("HYPE_GUI_TESTS") == "0")
            QSKIP("HYPE_GUI_TESTS=0 skips the window-level tests");
        Deck deck;
        deck.editSource("# First\n---\n# Last\n");
        QQuickStyle::setStyle("Basic");
        qmlRegisterType<SlideItem>("Hype", 1, 0, "SlideCanvas");
        qmlRegisterType<AppTheme>("Hype", 1, 0, "AppTheme");
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("deck", &deck);
        engine.addImageProvider("slides", new Thumbnails(&deck));
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        auto presenterWindow = window->findChild<QQuickWindow *>("presenterWindow");
        QVERIFY(presenterWindow);

        // Screens are matched by connector name and position, never by object identity.
        auto screen = [](const QString &name, int x) {
            return QVariantMap{{"name", name}, {"virtualX", x}, {"virtualY", 0}};
        };
        auto pick = [&](const QVariantMap &current, const QVariantList &screens) {
            QVariant result;
            if (!QMetaObject::invokeMethod(window, "presentationScreens",
                                           Q_RETURN_ARG(QVariant, result), Q_ARG(QVariant, current),
                                           Q_ARG(QVariant, screens)))
                return QStringList{"invoke failed"};
            const auto picked = result.toMap();
            const QString notes = picked.value("notes").toMap().value("name").toString();
            return QStringList{picked.value("audience").toMap().value("name").toString(),
                               notes.isEmpty() ? "none" : notes};
        };
        const auto laptop = screen("eDP-1", 0), hdmi = screen("HDMI-A-1", 1920),
                   dock = screen("DP-4", 1920);
        QCOMPARE(pick(laptop, {laptop}), QStringList({"eDP-1", "none"}));
        QCOMPARE(pick(laptop, {laptop, dock}), QStringList({"DP-4", "eDP-1"}));
        QCOMPARE(pick(laptop, {dock, laptop, hdmi}), QStringList({"HDMI-A-1", "eDP-1"}));
        QCOMPARE(pick(hdmi, {hdmi, laptop}), QStringList({"HDMI-A-1", "eDP-1"}));
        QCOMPARE(pick(dock, {laptop, dock}), QStringList({"DP-4", "eDP-1"}));
        QCOMPARE(pick(hdmi, {dock, hdmi, laptop}), QStringList({"HDMI-A-1", "eDP-1"}));
        auto notes = presenterWindow->findChild<QObject *>("presenterNotes");
        QVERIFY(notes);
        deck.editSource("# One\n<!-- First note -->\n---\n# Two\n<!-- Second note -->\n");
        QCOMPARE(notes->property("text").toString(), QString("First note"));
        deck.select(1);
        QCOMPARE(notes->property("text").toString(), QString("Second note"));

        // Closing with unsaved changes while presenting brings the editor back before asking.
        QVERIFY(deck.dirty());
        QVERIFY(QMetaObject::invokeMethod(window, "togglePresent"));
        QVERIFY(window->property("presenting").toBool());
        QTRY_COMPARE(window->visibility(), QWindow::FullScreen);
        window->close();
        QVERIFY(window->isVisible());
        QVERIFY(!window->property("presenting").toBool());
        QVERIFY(!presenterWindow->isVisible());
        QTRY_VERIFY(window->visibility() != QWindow::FullScreen);
        QTRY_VERIFY(window->property("popupOpen").toBool());
        window->setProperty("allowClose", true);
        window->close();
    }
    void presenterViewUsesSeparateScreens() {
        if (qEnvironmentVariable("HYPE_GUI_TESTS") == "0")
            QSKIP("HYPE_GUI_TESTS=0 skips the window-level tests");
        const auto screens = QGuiApplication::screens();
        if (screens.size() != 2)
            QSKIP("Run with offscreen:configfile=tests/fixtures/presenter-screens.json");
        QScreen *laptop = nullptr, *external = nullptr;
        for (auto *screen : screens) {
            if (screen->name().startsWith("eDP"))
                laptop = screen;
            else
                external = screen;
        }
        if (!laptop || !external)
            QSKIP("This check needs a laptop panel and an external display");
        QTemporaryDir tmp;
        QVERIFY(QDir().mkpath(tmp.filePath("images")));
        QVERIFY(
            QFile::copy(QFINDTESTDATA("fixtures/animated.webp"), tmp.filePath("images/demo.webp")));
        Deck deck;
        QVERIFY(deck.savePath(tmp.filePath("talk.md")));
        deck.editSource("# One\n<!-- First note -->\n---\n# Two\n<!-- Second note -->\n"
                        "---\n![loop](demo.webp)\n<!-- Last note -->\n");
        QQuickStyle::setStyle("Basic");
        qmlRegisterType<SlideItem>("Hype", 1, 0, "SlideCanvas");
        qmlRegisterType<AppTheme>("Hype", 1, 0, "AppTheme");
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("deck", &deck);
        engine.addImageProvider("slides", new Thumbnails(&deck));
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        auto presenter = window->findChild<QQuickWindow *>("presenterWindow");
        QVERIFY(presenter);
        auto notes = presenter->findChild<QQuickItem *>("presenterNotes");
        QVERIFY(notes);
        window->setScreen(laptop);
        window->setGeometry(QRect(laptop->geometry().topLeft() + QPoint(30, 20), QSize(1200, 760)));
        window->showNormal();
        window->requestActivate();
        QTRY_COMPARE(window->screen(), laptop);
        QTRY_VERIFY(window->isActive());
        QTest::qWait(100);
        const QRect original = window->geometry();
        QTest::keyClick(window, Qt::Key_F5);
        QTRY_VERIFY(window->property("presenting").toBool());
        QTRY_COMPARE(window->screen(), external);
        QTRY_COMPARE(window->visibility(), QWindow::FullScreen);
        QTRY_VERIFY(presenter->isVisible());
        QCOMPARE(presenter->screen(), laptop);
        presenter->requestActivate();
        QTRY_VERIFY(presenter->isActive());
        notes->forceActiveFocus();
        QTest::keyClick(presenter, Qt::Key_Right);
        QTRY_COMPARE(deck.selected(), 1);
        QCOMPARE(notes->property("text").toString(), QString("Second note"));
        QTest::keyClick(presenter, Qt::Key_F5, Qt::ShiftModifier);
        QTRY_COMPARE(deck.selected(), 0);
        QTest::keyClick(presenter, Qt::Key_End);
        QTRY_COMPARE(deck.selected(), 2);
        auto loader = window->findChild<QObject *>("animationLoader");
        QVERIFY(loader);
        QTRY_VERIFY(loader->property("item").value<QObject *>());
        auto animation = loader->property("item").value<QObject *>();
        QTRY_VERIFY(!animation->property("paused").toBool());
        QTest::keyClick(presenter, Qt::Key_Space);
        QTRY_VERIFY(animation->property("paused").toBool());
        QTest::keyClick(presenter, Qt::Key_Escape);
        QTRY_VERIFY(!window->property("presenting").toBool());
        QTRY_VERIFY(!presenter->isVisible());
        QTRY_COMPARE(window->screen(), laptop);
        QTRY_COMPARE(window->geometry(), original);
        QTRY_COMPARE(window->visibility(), QWindow::Windowed);
        // Starting on the audience output keeps it there, and closing Notes ends the show.
        window->setScreen(external);
        window->setPosition(external->geometry().topLeft());
        window->showMaximized();
        QTRY_COMPARE(window->screen(), external);
        QTest::keyClick(window, Qt::Key_F5);
        QTRY_VERIFY(presenter->isVisible());
        QCOMPARE(window->screen(), external);
        QCOMPARE(presenter->screen(), laptop);
        presenter->close();
        QTRY_VERIFY(!window->property("presenting").toBool());
        QTRY_COMPARE(window->visibility(), QWindow::Maximized);
        QCOMPARE(window->screen(), external);
        window->setProperty("allowClose", true);
        window->close();
    }
    void placeMenuPlacesImage() {
        if (qEnvironmentVariable("HYPE_GUI_TESTS") == "0")
            QSKIP("HYPE_GUI_TESTS=0 skips the window-level tests");
        Deck deck;
        deck.editSource("# Headline\n\n![](logo.png)\n");
        QQuickStyle::setStyle("Basic");
        qmlRegisterType<SlideItem>("Hype", 1, 0, "SlideCanvas");
        qmlRegisterType<AppTheme>("Hype", 1, 0, "AppTheme");
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("deck", &deck);
        engine.addImageProvider("slides", new Thumbnails(&deck));
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        auto place = window->findChild<QObject *>("placeMenu");
        QVERIFY(place);
        QTRY_COMPARE(place->property("count").toInt(), 9);
        QQuickItem *bottomRight = nullptr;
        QVERIFY(QMetaObject::invokeMethod(place, "itemAt", Q_RETURN_ARG(QQuickItem *, bottomRight),
                                          Q_ARG(int, 8)));
        QVERIFY(bottomRight);
        QCOMPARE(bottomRight->property("text").toString(), QString("Bottom right"));
        QVERIFY(QMetaObject::invokeMethod(bottomRight, "triggered"));
        QCOMPARE(parseMedia(deck.slideSource(), {}).position, QString("bottom-right"));
        QTRY_VERIFY(bottomRight->property("checked").toBool());
        // Small, the default size, is checked; backgrounds are off while placed.
        auto size = window->findChild<QObject *>("sizeMenu");
        QVERIFY(size);
        QQuickItem *small = nullptr;
        QVERIFY(QMetaObject::invokeMethod(size, "itemAt", Q_RETURN_ARG(QQuickItem *, small),
                                          Q_ARG(int, 0)));
        QTRY_VERIFY(small->property("checked").toBool());
        QVERIFY(size->property("enabled").toBool());
        auto white = window->findChild<QObject *>("whiteBackgroundItem");
        QVERIFY(white);
        QTRY_VERIFY(!white->property("enabled").toBool());
        deck.setMediaMode("fit");
        QTRY_VERIFY(white->property("enabled").toBool());
        QTRY_VERIFY(!size->property("enabled").toBool());
        // Videos cannot be placed.
        deck.editSlide("![](demo.mp4)");
        QTRY_VERIFY(!place->property("enabled").toBool());
        window->setProperty("allowClose", true);
        window->close();
    }
    void fencesAndFrontMatter() {
        QString source = "---\ntitle: Test\n---\n\n# "
                         "One\n\n---\n\n````ruby\n---\n```\n````\n\n---\n\n~~~sh\n---\n~~~\n";
        auto parsed = parseDeck(source);
        QCOMPARE(parsed.slides.size(), 3);
        QVERIFY(parsed.error.isEmpty());
        QCOMPARE(scalar(parsed.header, "title"), "Test");
        QCOMPARE(scalar("---\ntitle: '\n---\n", "title"), "'");
        QVERIFY(parsed.slides[1].source.contains("---"));
        for (auto &s : parsed.slides)
            QCOMPARE(source.mid(s.start, s.end - s.start), s.source);
        Deck d;
        d.editSource(source);
        for (int position : {0, int(source.indexOf("title")), parsed.slides[0].start - 1,
                             parsed.slides[0].start}) {
            d.select(2);
            d.selectAt(position);
            QCOMPARE(d.selected(), 0);
        }
        d.selectAt(parsed.slides[1].start);
        QCOMPARE(d.selected(), 1);
    }
    void newDeckTitleFollowsFileName() {
        QTemporaryDir tmp;
        Deck d;
        QCOMPARE(d.title(), "Untitled");
        QVERIFY(d.savePath(tmp.filePath("talk.md")));
        QCOMPARE(d.title(), "talk");
        d.newDeck();
        QCOMPARE(d.title(), "Untitled");
        QVERIFY(d.savePath(tmp.filePath("second_talk.md")));
        QCOMPARE(d.title(), "second_talk");
    }
    void emptyBoundariesAndUnicode() {
        auto p = parseDeck("# Æble 🍎\n---\n\n---\n");
        QCOMPARE(p.slides.size(), 3);
        QCOMPARE(p.slides[0].source, QString::fromUtf8("# Æble 🍎\n"));
        QCOMPARE(p.slides[2].source, QString());
    }
    void reorderDuplicateUndoSave() {
        QTemporaryDir tmp;
        QString path = tmp.path() + "/talk.md";
        QString original = "---\ntitle: Test\n---\n\n# One\n\n---\n\n<!-- keep me "
                           "-->\n# Two\n\n---\n\n# Three";
        write(path, original);
        Deck d;
        QVERIFY(d.loadPath(path));
        QString third = d.slide(2), second = d.slide(1);
        d.moveSlide(2, 0);
        QCOMPARE(d.selected(), 0);
        QCOMPARE(d.slide(0).trimmed(), third.trimmed());
        QCOMPARE(d.slide(2).trimmed(), second.trimmed());
        d.undo();
        QCOMPARE(d.source(), original);
        d.redo();
        QCOMPARE(d.slide(0).trimmed(), third.trimmed());
        d.select(2);
        d.duplicateSlide();
        QCOMPARE(d.count(), 4);
        QCOMPARE(d.slide(2).trimmed(), d.slide(3).trimmed());
        d.addSlide();
        QCOMPARE(d.count(), 5);
        QVERIFY(d.slideSource().trimmed().isEmpty());
        d.editSlide("# New");
        QCOMPARE(d.count(), 5);
        QVERIFY(d.savePath(path));
        Deck reopened;
        QVERIFY(reopened.loadPath(path));
        QCOMPARE(reopened.source(), d.source());
        d.undo();
        QVERIFY(d.slideSource().trimmed().isEmpty());
        d.undo();
        QCOMPARE(d.count(), 4);
    }
    void editingCannotEatSeparator() {
        Deck d;
        d.editSource("# One\n---\n# Two\n");
        d.select(0);
        d.editSlide("# Changed");
        QCOMPARE(d.count(), 2);
        QCOMPARE(d.slide(1), QString("# Two\n"));
    }
    void singleSlideEditorPadding() {
        Deck d;
        const QString original =
            "# First\n\n---\n\n\n    indented  \n\nparagraph  \n\n\n---\n\n# Last\n";
        d.editSource(original);
        d.select(1);
        const QString content = "    indented  \n\nparagraph  ";
        QCOMPARE(d.slideText(), content);
        QCOMPARE(d.source(), original); // Viewing a slide doesn't rewrite the document.
        d.editSlide(content + "more");
        QCOMPARE(d.slideText(), content + "more");
        QCOMPARE(d.source(),
                 "# First\n\n---\n\n    indented  \n\nparagraph  more\n\n---\n\n# Last\n");
        QCOMPARE(d.count(), 3);
        d.undo();
        QCOMPARE(d.source(), original);
        d.editSlide("");
        QCOMPARE(d.slideText(), QString());
        QCOMPARE(d.source(), "# First\n\n---\n\n---\n\n# Last\n");
        QCOMPARE(d.count(), 3);
        d.editSource("---\r\ntitle: CRLF\r\n---\r\n\r\n# Title\r\n\r\n---\r\n\r\n# Next\r\n");
        d.select(0);
        QCOMPARE(d.slideText(), "# Title");
        d.editSource("# One slide\n");
        QCOMPARE(d.slideText(), "# One slide");
        d.editSlide("# Changed\n\n");
        QCOMPARE(d.source(), "# Changed\n");
    }
    void slideRangeOperations() {
        Deck d;
        const QString original = "---\ntitle: Ranges\n---\n# A\n---\n# B\n![](photo.png)\n"
                                 "---\n# C\n```text\n---\n```\n---\n# D\n---\n# E\n";
        d.editSource(original);
        const QString b = d.slide(1), c = d.slide(2);
        d.select(1);
        d.extendSelection(3);
        QCOMPARE(d.selectionCount(), 3);
        d.extendSelection(2);
        QCOMPARE(d.selectionCount(), 2);
        QCOMPARE(d.source(), original);
        d.moveSelection(1);
        QCOMPARE(d.selectionFirst(), 2);
        QCOMPARE(d.selectionLast(), 3);
        QCOMPARE(d.selected(), 3);
        QCOMPARE(d.slide(2).trimmed(), b.trimmed());
        QCOMPARE(d.slide(3).trimmed(), c.trimmed());
        d.undo();
        QCOMPARE(d.source(), original);
        QCOMPARE(d.selectionFirst(), 1);
        QCOMPARE(d.selectionLast(), 2);
        d.redo();
        QCOMPARE(d.selectionFirst(), 2);
        d.dropSelection(0);
        QCOMPARE(d.slide(0).trimmed(), b.trimmed());
        QCOMPARE(d.slide(1).trimmed(), c.trimmed());
        QCOMPARE(d.selectionCount(), 2);
        const QString atStart = d.source();
        d.moveSelection(-1);
        d.dropSelection(1);
        QCOMPARE(d.source(), atStart);

        d.select(1);
        d.extendSelection(0); // Preserve the active end of a backward range.
        d.dropSelection(d.count());
        QCOMPARE(d.selected(), 3);
        QCOMPARE(d.selectionLast(), 4);
        QCOMPARE(d.slide(3).trimmed(), b.trimmed());
        QCOMPARE(d.slide(4).trimmed(), c.trimmed());
        d.duplicateSlide();
        QCOMPARE(d.count(), 7);
        QCOMPARE(d.selectionFirst(), 5);
        QCOMPARE(d.selectionLast(), 6);
        QCOMPARE(d.slide(5).trimmed(), b.trimmed());
        QCOMPARE(d.slide(6).trimmed(), c.trimmed());
        d.deleteSlide();
        QCOMPARE(d.count(), 5);
        d.undo();
        QCOMPARE(d.selectionCount(), 2);
        QCOMPARE(d.count(), 7);
        d.select(0);
        d.extendSelection(d.count() - 1);
        d.deleteSlide();
        QCOMPARE(d.count(), 1);
        QCOMPARE(d.selectionCount(), 1);
        QVERIFY(d.slideSource().trimmed().isEmpty());
        d.undo();
        QCOMPARE(d.selectionCount(), 7);
    }
    void deleteLastAndUndo() {
        Deck d;
        QString original = d.source();
        d.deleteSlide();
        QCOMPARE(d.count(), 1);
        QVERIFY(d.slideSource().trimmed().isEmpty());
        d.undo();
        QCOMPARE(d.source(), original);
    }
    void saveDetectsExternalChanges() {
        QTemporaryDir tmp;
        QString path = tmp.path() + "/talk.md";
        write(path, "# Original\n");
        Deck d;
        QVERIFY(d.loadPath(path));
        d.editSlide("# Local\n");
        write(path, "# External\n");
        QVERIFY(!d.savePath(path));
        QFile f(path);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray("# External\n"));
    }
    void inlineSvg() {
        const QString chart = "# Growth\n\n```svg\n<svg viewBox=\"0 0 200 100\">\n"
                              "  <rect width=\"200\" height=\"100\" fill=\"var(--accent)\"/>\n"
                              "  <text x=\"10\" y=\"50\">Requests per second</text>\n</svg>\n```\n";
        const auto media = parseMedia(chart, "/tmp");
        QVERIFY(media.svg.startsWith("<svg viewBox"));
        QCOMPARE(media.text.trimmed(), QString("# Growth"));
        QVERIFY(media.file.isEmpty());
        QVERIFY(slideProblems(chart, "/tmp").isEmpty());
        QVERIFY(!slideProblems("```svg\n```\n", "/tmp").isEmpty());
        QVERIFY(slideProblems(chart + chart, "/tmp").join(' ').contains("one media item"));
        const QString spacedAttributes =
            "```svg\n<svg xmlns = \"http://www.w3.org/2000/svg\" "
            "viewBox = \"0 0 1 1\" fill = \"red\" color = \"red\" font-family = \"sans\"/>\n```\n";
        QVERIFY(slideProblems(spacedAttributes, "/tmp").isEmpty());
        // Mistakes name their line within the block, or what to use instead.
        QVERIFY(slideProblems("```svg\n<svg viewBox=\"0 0 1 1\">\n<rect>\n</svg>\n```", "/tmp")
                    .value(0)
                    .startsWith("SVG line 3: "));
        QVERIFY(slideProblems(
                    "```svg\n<svg viewBox=\"0 0 1 1\"><rect fill=\"var(--purple)\"/></svg>\n```",
                    "/tmp")
                    .value(0)
                    .startsWith("Unknown theme color --purple; use --background"));
        QVERIFY(
            slideProblems("```svg\n<svg><rect/></svg>\n```", "/tmp").value(0).contains("viewBox"));
        QVERIFY(slideProblems("![](photo.jpg)\n\n```svg\n<svg viewBox=\"0 0 1 1\"/>\n```", "/tmp")
                    .join(' ')
                    .contains("one media item"));
        // Drawn in the theme's colors, below the headline's band.
        QVariantMap palette{{"background", "#1a1b26"},
                            {"foreground", "#c0caf5"},
                            {"accent", "#7aa2f7"},
                            {"font", "JetBrains Mono"}};
        auto drawn = [&] {
            QImage image(960, 540, QImage::Format_ARGB32_Premultiplied);
            QPainter painter(&image);
            paintSlide(&painter, image.rect(), chart, "/tmp", palette);
            return image;
        };
        QImage image = drawn();
        QCOMPARE(image.pixelColor(480, 300), QColor("#7aa2f7"));
        QCOMPARE(image.pixelColor(480, 100), QColor("#1a1b26"));
        palette["accent"] = "#e0af68";
        QCOMPARE(drawn().pixelColor(480, 300), QColor("#e0af68"));
        // In a PDF it stays vector: text, and no embedded picture.
        QTemporaryDir tmp;
        write(tmp.path() + "/talk.md", chart);
        Deck deck;
        QVERIFY(deck.loadPath(tmp.path() + "/talk.md"));
        QVERIFY(deck.exportPdf(tmp.path() + "/talk.pdf"));
        QPdfDocument pdf;
        QCOMPARE(pdf.load(tmp.path() + "/talk.pdf"), QPdfDocument::Error::None);
        QVERIFY(pdf.getAllText(0).text().contains("Requests per second"));
        QFile file(tmp.path() + "/talk.pdf");
        QVERIFY(file.open(QIODevice::ReadOnly));
        QVERIFY(!file.readAll().contains("/Subtype /Image"));
        write(tmp.filePath("frame.md"),
              "---\nframe: Frame\ncolor_accent: \"#e0af68\"\n---\n\n"
              "<Define name=\"Frame\">\n{children}\n</Define>\n");
        write(tmp.filePath("framed.md"), "---\ntemplate: frame.md\n---\n\n" + chart);
        QVERIFY(deck.loadPath(tmp.filePath("framed.md")));
        QCOMPARE(renderSlide(deck, 0).pixelColor(960, 600), QColor("#e0af68"));
    }
    void mediaDefaultsAndDirectives() {
        auto m = parseMedia("![](<City at night.JPG>)\n\n# Hello", "/tmp/deck");
        QCOMPARE(m.path, QString("/tmp/deck/images/City at night.JPG"));
        QVERIFY(m.span);
        QCOMPARE(m.overlay, .25);
        m = parseMedia("![fit](images/chart.png)\n\n# Chart", "/tmp/deck");
        QVERIFY(!m.span);
        QCOMPARE(m.path, QString("/tmp/deck/images/chart.png"));
        m = parseMedia("![span loop muted poster=\"demo still.jpg\"](demo.MP4)", "/tmp/deck");
        QVERIFY(m.video && m.span && m.loop && m.muted);
        QCOMPARE(m.poster, QString("/tmp/deck/images/demo still.jpg"));
        m = parseMedia("![autoplay=false](demo.mp4)", "/tmp/deck");
        QVERIFY(!m.autoplay);
        m = parseMedia("![span fit](photo.jpg)", "/tmp/deck");
        QVERIFY(!m.error.isEmpty());
        // Side placement is gone; a lone "left" is ordinary alt text again.
        m = parseMedia("![left](photo.jpg)\n\n# Text", "/tmp/deck");
        QVERIFY(m.error.isEmpty());
        QVERIFY(m.span);
    }
    void placedImageDirectives() {
        auto m =
            parseMedia("# Headline\n\n![position=bottom-right size=10%](logo.png)", "/tmp/deck");
        QVERIFY(m.error.isEmpty());
        QVERIFY(m.placed());
        QCOMPARE(m.position, QString("bottom-right"));
        QCOMPARE(m.size, 10.0);
        QVERIFY(!m.span); // A headline no longer makes the image span.
        QCOMPARE(m.overlay, 0.0);
        QCOMPARE(mediaRect(m), QRectF(1920 - 60 - 192, 1080 - 60 - 108, 192, 108));
        m = parseMedia("![position=top-left size=50%](logo.png)", "/tmp/deck");
        QCOMPARE(mediaRect(m), QRectF(60, 60, 960, 540));
        m = parseMedia("![position=top](logo.png)", "/tmp/deck");
        QVERIFY(m.error.isEmpty());
        QCOMPARE(m.size, 10.0);
        QCOMPARE(mediaRect(m), QRectF((1920 - 192) / 2.0, 60, 192, 108));
        m = parseMedia("![size=20%](logo.png)", "/tmp/deck");
        QVERIFY(m.error.isEmpty());
        QCOMPARE(m.position, QString("center"));
        QCOMPARE(mediaRect(m), QRectF((1920 - 384) / 2.0, (1080 - 216) / 2.0, 384, 216));
        QCOMPARE(parseMedia("![size=12.5%](logo.png)", "/tmp/deck").size, 12.5);
        QVERIFY(!parseMedia("![](logo.png)", "/tmp/deck").placed());
        // Every position maps to one alignment, shared by painting and the preview.
        QCOMPARE(mediaPositions().size(), 9);
        QCOMPARE(parseMedia("![](logo.png)", "/tmp/deck").alignment, Qt::AlignCenter);
        QCOMPARE(parseMedia("![position=bottom-right](logo.png)", "/tmp/deck").alignment,
                 Qt::AlignRight | Qt::AlignBottom);
        QCOMPARE(parseMedia("![position=left](logo.png)", "/tmp/deck").alignment,
                 Qt::AlignLeft | Qt::AlignVCenter);
        QCOMPARE(parseMedia("![position=top](logo.png)", "/tmp/deck").alignment,
                 Qt::AlignHCenter | Qt::AlignTop);
        for (const QString &bad :
             {QString("position=middle"), QString("size=0%"), QString("size=101%"),
              QString("size=10"), QString("size=nan%"), QString("size=NaN%"), QString("size=1e1%"),
              QString("size=%"), QString("size=-5%"), QString("fit position=left"),
              QString("span size=10%"), QString("position=left background=white"),
              QString("position=left overlay=0.5")}) {
            const auto invalid = parseMedia("![" + bad + "](logo.png)", "/tmp/deck");
            QVERIFY2(!invalid.error.isEmpty(), qPrintable(bad));
            QVERIFY2(qIsFinite(mediaRect(invalid).width()), qPrintable(bad));
        }
        QVERIFY(!parseMedia("![position=left](demo.mp4)", "/tmp/deck").error.isEmpty());
        // Errors never echo the author's value, which may hold markup.
        QCOMPARE(parseMedia("![position=\"<b>x</b>\"](logo.png)", "/tmp/deck").error,
                 QString("Unknown position"));
    }
    void largePlacedImagesStayOnTheSlide() {
        const QRectF slide(0, 0, 1920, 1080);
        // The margin shrinks to nothing as the box reaches the whole slide.
        for (const QString &position : mediaPositions())
            QCOMPARE(mediaRect(parseMedia("![position=" + position + " size=100%](logo.png)", {})),
                     slide);
        for (const QString &position : mediaPositions()) {
            const QRectF rect =
                mediaRect(parseMedia("![position=" + position + " size=95%](logo.png)", {}));
            QVERIFY2(slide.contains(rect), qPrintable(position));
            QCOMPARE(rect.size(), QSizeF(1824, 1026));
        }
        // A corner box keeps an equal gap on both of its sides once the margin shrinks.
        const QRectF corner =
            mediaRect(parseMedia("![position=bottom-right size=95%](logo.png)", {}));
        QCOMPARE(1920 - corner.right(), 27.0);
        QCOMPARE(1080 - corner.bottom(), 27.0);
    }
    void placedImageLeavesTextLayoutAlone() {
        QTemporaryDir tmp;
        QVERIFY(QDir().mkpath(tmp.path() + "/images"));
        QImage logo(40, 20, QImage::Format_RGB32);
        logo.fill(Qt::red);
        QVERIFY(logo.save(tmp.path() + "/images/logo.png"));
        Deck deck;
        QVERIFY(deck.savePath(tmp.path() + "/talk.md"));
        const QString text = "# Quarterly results\n\n- Revenue up\n- Churn down\n";
        const QString placed = text + "\n![position=bottom-right size=10%](logo.png)\n";
        auto render = [&](const QString &source) {
            QImage image(1920, 1080, QImage::Format_ARGB32_Premultiplied);
            QPainter p(&image);
            paintSlide(&p, image.rect(), source, deck.baseDir(), deck.palette());
            return image;
        };
        const QImage plain = render(text), withLogo = render(placed);
        const QRect box = mediaRect(parseMedia(placed, deck.baseDir())).toAlignedRect();
        int differences = 0;
        for (int y = 0; y < 1080; ++y)
            for (int x = 0; x < 1920; ++x)
                if (!box.contains(x, y) && plain.pixel(x, y) != withLogo.pixel(x, y))
                    ++differences;
        // Same font size, position, and colors as the slide without an image.
        QCOMPARE(differences, 0);
    }
    void placedImageKeepsSlideColors() {
        QTemporaryDir tmp;
        QVERIFY(QDir().mkpath(tmp.path() + "/images"));
        QImage logo(40, 20, QImage::Format_RGB32);
        logo.fill(Qt::red);
        QVERIFY(logo.save(tmp.path() + "/images/logo.png"));
        Deck deck;
        QVERIFY(deck.savePath(tmp.path() + "/talk.md"));
        const QString source = "<!-- hype: background=\"#204060\" foreground=\"#f0e0a0\" -->\n"
                               "# Headline\n\n![position=bottom-right size=10%](logo.png)";
        QImage slide(1920, 1080, QImage::Format_ARGB32_Premultiplied);
        QPainter p(&slide);
        paintSlide(&p, slide.rect(), source, deck.baseDir(), deck.palette());
        p.end();
        QCOMPARE(slide.pixelColor(10, 10), QColor("#204060"));
        QCOMPARE(slide.pixelColor(1850, 1010), QColor(Qt::red));
        // The headline uses the slide's own text color, not the white used over pictures.
        bool slideInk = false, white = false;
        for (int y = 0; y < 1080; y += 2)
            for (int x = 0; x < 1920; x += 2) {
                const QColor c = slide.pixelColor(x, y);
                slideInk = slideInk || c == QColor("#f0e0a0");
                white = white || (c.red() > 250 && c.green() > 250 && c.blue() > 250);
            }
        QVERIFY(slideInk);
        QVERIFY(!white);
        // With only a text color set, the theme background stays: no fill matching the red logo.
        slide.fill(Qt::transparent);
        p.begin(&slide);
        paintSlide(&p, slide.rect(),
                   "<!-- hype: foreground=\"#f0e0a0\" -->\n# Headline\n\n"
                   "![position=bottom-right size=10%](logo.png)",
                   deck.baseDir(), deck.palette());
        p.end();
        QCOMPARE(slide.pixelColor(10, 10), QColor(deck.palette()["background"].toString()));
    }
    void placedImageKeepsThemeLayout() {
        QTemporaryDir tmp;
        QVERIFY(QDir().mkpath(tmp.path() + "/images"));
        QImage logo(40, 20, QImage::Format_RGB32);
        logo.fill(Qt::red);
        QVERIFY(logo.save(tmp.path() + "/images/logo.png"));
        Deck deck;
        QVERIFY(deck.savePath(tmp.path() + "/talk.md"));
        const QString source = "# Headline\n\n![position=bottom-right size=10%](logo.png)";
        QImage slide(1920, 1080, QImage::Format_ARGB32_Premultiplied);
        QPainter p(&slide);
        paintSlide(&p, slide.rect(), source, deck.baseDir(), deck.palette());
        p.end();
        // A 2:1 logo in a 192x108 box is 192x96, pinned to the bottom-right margin.
        QCOMPARE(slide.pixelColor(1850, 1010), QColor(Qt::red));
        QCOMPARE(slide.pixelColor(1675, 930), QColor(Qt::red));
        const QColor background(deck.palette()["background"].toString());
        QCOMPARE(slide.pixelColor(1850, 915), background);
        QCOMPARE(slide.pixelColor(10, 10), background); // No overlay or edge-color fill.
        // The PDF places the logo in the same corner.
        deck.editSource(source);
        QVERIFY(deck.exportPdf(tmp.filePath("talk.pdf")));
        QPdfDocument pdf;
        QCOMPARE(pdf.load(tmp.filePath("talk.pdf")), QPdfDocument::Error::None);
        const QImage page = pdf.render(0, QSize(1920, 1080));
        const QColor corner = page.pixelColor(1850, 1010), outside = page.pixelColor(1850, 900);
        QVERIFY2(corner.red() > 200 && corner.green() < 60, qPrintable(corner.name()));
        QVERIFY2(outside.red() < 100, qPrintable(outside.name()));
        // A missing placed image keeps its placeholder inside the small box.
        slide.fill(Qt::transparent);
        p.begin(&slide);
        paintSlide(&p, slide.rect(), "![position=bottom-right size=10%](gone.png)", deck.baseDir(),
                   deck.palette());
        p.end();
        const QRectF box = mediaRect(parseMedia("![position=bottom-right size=10%](gone.png)", {}));
        for (int y = 0; y < 1000; ++y) // The error banner fills the bottom 80 pixels.
            for (int x = 0; x < 1920; ++x)
                if (!box.contains(x, y) && slide.pixelColor(x, y) != background)
                    QFAIL(qPrintable(
                        QString("Placeholder drawn outside its box at %1,%2").arg(x).arg(y)));
    }
    void codeIsNotMedia() {
        QString source = "```markdown\n![](missing.png)\n<!-- Keep this code -->\n```";
        auto media = parseMedia(source, "/tmp");
        QVERIFY(media.file.isEmpty());
        QVERIFY(media.text.contains("<!-- Keep this code -->"));
        QVERIFY(slideProblems(source, "/tmp").isEmpty());
        QVERIFY(parseMedia("An inline `![](missing.png)` example.", "/tmp").file.isEmpty());
    }
    void titleLayoutKeepsChartAndHeadingInPlace() {
        QTemporaryDir tmp;
        QVERIFY(QDir().mkpath(tmp.path() + "/images"));
        QImage picture(1920, 1080, QImage::Format_RGB32);
        picture.fill(Qt::blue);
        QVERIFY(picture.save(tmp.path() + "/images/chart.png"));
        Deck deck;
        QVERIFY(deck.savePath(tmp.path() + "/talk.md"));
        deck.editSlide("![layout=title](chart.png)\n\n# Downloads");
        const auto first = parseMedia(deck.slideSource(), deck.baseDir());
        QVERIFY(first.error.isEmpty());
        QCOMPARE(first.heading, QString("# Downloads"));
        QVERIFY(first.text.trimmed().isEmpty());
        QVERIFY(!first.span);
        QCOMPARE(first.overlay, 0.0);
        Thumbnails provider(&deck);
        const auto chart = provider.requestImage(deck.renderId(0), nullptr, QSize(1920, 1080));
        QCOMPARE(chart.pixelColor(1000, 300), QColor(Qt::blue));
        deck.editSlide(
            "![layout=title overlay=0.65](chart.png)\n\n# Downloads\n\n**87,184** downloads");
        const auto reveal = parseMedia(deck.slideSource(), deck.baseDir());
        QCOMPARE(mediaRect(first), mediaRect(reveal));
        QCOMPARE(reveal.text.trimmed(), QString("**87,184** downloads"));
        const auto stats = provider.requestImage(deck.renderId(0), nullptr, QSize(1920, 1080));
        // The whole backdrop dims uniformly, including the title area and margins.
        QCOMPARE(stats.pixelColor(20, 20), stats.pixelColor(20, 300));
        QCOMPARE(stats.pixelColor(20, 20), stats.pixelColor(1900, 1060));
        QVERIFY(stats.pixelColor(20, 20).blue() < chart.pixelColor(20, 20).blue());
        QVERIFY(stats.pixelColor(1000, 300).blue() < 100);
        // The title itself stays in place and is painted above the dimming layer.
        const QColor headingInk(deck.palette().value("foreground").toString());
        int headingPixels = 0, preservedHeadingPixels = 0;
        for (int y = 0; y < 190; ++y)
            for (int x = 0; x < 1920; ++x)
                if (chart.pixelColor(x, y) == headingInk) {
                    ++headingPixels;
                    if (stats.pixelColor(x, y) == headingInk)
                        ++preservedHeadingPixels;
                }
        QVERIFY(headingPixels > 100);
        QCOMPARE(preservedHeadingPixels, headingPixels);
        deck.editSlide("![layout=title](chart.png)\n\n# Community plugins");
        const auto renamed = provider.requestImage(deck.renderId(0), nullptr, QSize(1920, 1080));
        QVERIFY(renamed.copy(0, 0, 1920, 190) != chart.copy(0, 0, 1920, 190));
        QCOMPARE(renamed.copy(0, 190, 1920, 890), chart.copy(0, 190, 1920, 890));
        deck.setMediaMode("overlay");
        QVERIFY(parseMedia(deck.slideSource(), deck.baseDir()).heading.isEmpty());
        QVERIFY(deck.slideSource().contains("# Community plugins"));
        QVERIFY(!parseMedia("![layout=title](chart.png)", tmp.path()).error.isEmpty());
        QVERIFY(!parseMedia("![layout=unknown](chart.png)\n# Title", tmp.path()).error.isEmpty());
    }
    void splitLayoutKeepsTextBesideSharpMedia() {
        QTemporaryDir tmp;
        QVERIFY(QDir().mkpath(tmp.path() + "/images"));
        QImage picture(790, 790, QImage::Format_RGB32);
        picture.fill(Qt::black);
        QPainter painter(&picture);
        painter.fillRect(QRect(395, 0, 395, 790), Qt::white);
        painter.end();
        QVERIFY(picture.save(tmp.path() + "/images/art.png"));
        Deck deck;
        QVERIFY(deck.savePath(tmp.path() + "/talk.md"));
        deck.editSlide("![layout=split](art.png)");
        Thumbnails provider(&deck);
        const auto empty = provider.requestImage(deck.renderId(0), nullptr, QSize(1920, 1080));
        deck.editSlide("![layout=split](art.png)\n\n**Episode 22**\n\n# I tried Omarchy for the "
                       "first time\n\nUnrehearsed.");
        const auto media = parseMedia(deck.slideSource(), deck.baseDir());
        QVERIFY(media.error.isEmpty());
        QVERIFY(!media.span);
        QCOMPARE(media.overlay, 0.0);
        QVERIFY(media.heading.isEmpty());
        QVERIFY(media.text.contains("# I tried Omarchy"));
        const auto titled = provider.requestImage(deck.renderId(0), nullptr, QSize(1920, 1080));
        // Native text cannot spill into or soften the artwork, or change its backdrop.
        QCOMPARE(titled.copy(950, 0, 970, 1080), empty.copy(950, 0, 970, 1080));
        QVERIFY(titled.copy(0, 0, 950, 1080) != empty.copy(0, 0, 950, 1080));
        QCOMPARE(titled.pixelColor(10, 10), QColor(deck.palette()["background"].toString()));
        QCOMPARE(titled.pixelColor(1424, 540), QColor(Qt::black));
        QCOMPARE(titled.pixelColor(1425, 540), QColor(Qt::white));
        const auto video = parseMedia("![layout=split](demo.mp4)\n\n# Demo", tmp.path());
        QCOMPARE(mediaRect(video), mediaRect(media));
        deck.setMediaMode("overlay");
        deck.setMediaMode("split");
        QCOMPARE(parseMedia(deck.slideSource(), deck.baseDir()).layout, QString("split"));
        QVERIFY(deck.slideSource().contains("# I tried Omarchy"));
    }
    void galleryGroupsKeepLabelsEditable() {
        QTemporaryDir tmp;
        QVERIFY(QDir().mkpath(tmp.path() + "/images"));
        QImage picture(100, 100, QImage::Format_RGB32);
        picture.fill(Qt::red);
        QVERIFY(picture.save(tmp.path() + "/images/first.png"));
        picture.fill(Qt::green);
        QVERIFY(picture.save(tmp.path() + "/images/second.png"));
        Deck deck;
        QVERIFY(deck.savePath(tmp.path() + "/talk.md"));
        const QString source = "<!-- hype: layout=\"gallery\" -->\n# Our teams\n"
                               "## First\n![](first.png)\n## Second\n![](second.png)\n"
                               "> More coming soon\n<!-- private notes -->";
        deck.editSlide(source);
        const auto media = parseMedia(source, tmp.path());
        QCOMPARE(media.layout, QString("gallery"));
        QCOMPARE(media.gallery.size(), 2);
        QCOMPARE(media.gallery[1].label, QString("Second"));
        QCOMPARE(media.footer, QString("More coming soon"));
        QVERIFY(slideProblems(source, tmp.path()).isEmpty());
        Thumbnails provider(&deck);
        const auto before = provider.requestImage(deck.renderId(0), nullptr, QSize(1920, 1080));
        QCOMPARE(before.pixelColor(530, 600), QColor(Qt::red));
        QCOMPARE(before.pixelColor(1390, 600), QColor(Qt::green));
        QString edited = source;
        edited.replace("## Second", "## Renamed");
        deck.editSlide(edited);
        const auto after = provider.requestImage(deck.renderId(0), nullptr, QSize(1920, 1080));
        QVERIFY(before.copy(985, 200, 805, 60) != after.copy(985, 200, 805, 60));
        QCOMPARE(before.copy(0, 275, 1920, 805), after.copy(0, 275, 1920, 805));
        QVERIFY(!slideProblems(source + "\n## Missing portrait", tmp.path()).isEmpty());
        edited = source;
        edited.replace("second.png", "missing.png");
        QVERIFY(slideProblems(edited, tmp.path()).contains("Missing media: missing.png"));
        QVERIFY(!slideProblems("![](first.png)\n![](second.png)", tmp.path()).isEmpty());
    }
    void componentsValidateWithSuggestions() {
        QTemporaryDir dir;
        auto problems = [&](const QString &slide) {
            return slideProblems(slide, dir.path()).join("\n");
        };
        QVERIFY(problems("<Crad title=\"x\"/>").contains("did you mean <Card>"));
        QVERIFY(problems("<Card titel=\"x\">Body</Card>").contains("did you mean title"));
        QVERIFY(problems("<Card icon=\"chart-barz\"/>").contains("chart-bar"));
        QVERIFY(problems("<Card tone=\"chartreuse-ish\"/>").contains("unknown color"));
        QVERIFY(problems("<Grid cols=\"20\">\n</Grid>").contains("1 to 12"));
        QVERIFY(problems("<Card header=\"banner\"/>").contains("tab, pill"));
        QVERIFY(problems("<Row>\n<Card/>").contains("never closed"));
        QVERIFY(problems("Text\n</Row>").contains("Unexpected </Row>"));
        QVERIFY(problems("<Image src=\"gone.png\"/>").contains("Missing image: gone.png"));
        QVERIFY(problems("# Title {algn=center}").contains("did you mean align"));
        QVERIFY(problems("<Chart>\nnot a table\n</Chart>").contains("Markdown table"));
        QVERIFY(problems("<Slot name=\"x\">\nText\n</Slot>").contains("template component"));
        // Indented children, inline content, heading attributes and data all check clean.
        QCOMPARE(problems("# Title {align=center}\n\n<Row gap=\"lg\">\n  <Card icon=\"rocket\" "
                          "title=\"Launch\" tone=\"accent\">\n"
                          "  **Bold** body\n  </Card>\n  <Stat value=\"42%\" label=\"Growth\" "
                          "trend=\"up\"/>\n"
                          "  <Pill tone=\"gradient\">New</Pill>\n</Row>\n\n<Chart "
                          "type=\"line\">\n| Year | Leads |\n"
                          "| --- | --- |\n| FY24 | 4,200 |\n| FY25 | 5,100 |\n</Chart>"),
                 QString());
    }
    void componentsLeavePlainSlidesAlone() {
        QVERIFY(!hasComponents("# Title\n\n- list"));
        QVERIFY(!hasComponents("```html\n<Card/>\n```"));
        QVERIFY(!hasComponents("<!-- <Card/> -->\n# Title"));
        QVERIFY(!hasComponents("Inline `<Card/>` code"));
        QVERIFY(!hasComponents("<div>html</div>"));
        QVERIFY(hasComponents("# Title\n<Card/>"));
        // Pictures inside components are not the slide's single media.
        const auto media = parseMedia("<Logos>\n![](a.png)\n![](b.png)\n</Logos>", ".");
        QVERIFY(media.file.isEmpty());
        QCOMPARE(media.layout, QString("components"));
        QVERIFY(slideProblems("<Logos>\n![](a.png)\n</Logos>", ".")
                    .join(" ")
                    .contains("Missing image: a.png"));
        QVERIFY(!slideProblems("<Logos>\n![](a.png)\n</Logos>", ".")
                     .join(" ")
                     .contains("one media item"));
    }
    void componentsReadMarkdownData() {
        bool ok = false;
        QCOMPARE(parseNumber("$1.2M", &ok), 1.2e6);
        QVERIFY(ok);
        QCOMPARE(parseNumber("42%"), 42.0);
        QCOMPARE(parseNumber("7,614"), 7614.0);
        QCOMPARE(parseNumber("<5%"), 5.0);
        QCOMPARE(parseNumber("**$15,000,000**"), 15e6);
        parseNumber("soon", &ok);
        QVERIFY(!ok);
        const Table table = parseTable(
            "| Year | A | B |\n| --- | :-: | --- |\n| FY24 | 1 | 2 |\n| FY25 | 3 | a \\| b |");
        QCOMPARE(table.header, QStringList({"Year", "A", "B"}));
        QCOMPARE(table.rows.size(), 2);
        QCOMPARE(table.rows[1][2], QString("a | b"));
        const auto items =
            parseItems("- :rocket: **Launch** Ship it\n  second line\n- Plain\n1. Numbered");
        QCOMPARE(items.size(), 3);
        QCOMPARE(items[0].icon, QString("rocket"));
        QCOMPARE(items[0].title, QString("Launch"));
        QVERIFY(items[0].text.startsWith("Ship it") && items[0].text.contains("second line"));
        QCOMPARE(items[1].text, QString("Plain"));
        QCOMPARE(items[2].text, QString("Numbered"));
    }
    void iconsResolveAndSearch() {
        QVERIFY(iconExists("rocket"));
        QVERIFY(iconExists("check-square")); // Deprecated names still resolve.
        QVERIFY(!iconExists("no-such-icon"));
        QVERIFY(searchIcons("chart").contains("chart-bar"));
        QCOMPARE(searchIcons("rocket").first(), QString("rocket"));
        QVERIFY(searchIcons("", 0).size() > 1500);
        QImage image(96, 96, QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::transparent);
        QPainter painter(&image);
        painter.setRenderHint(QPainter::Antialiasing);
        paintIcon(&painter, "circle", QRectF(0, 0, 96, 96), QColor("#ff0000"), 2);
        painter.end();
        // A circle of radius 10 on Lucide's 24-unit grid crosses the top centre.
        QVERIFY(image.pixelColor(48, 8).alpha() > 128);
        QCOMPARE(image.pixelColor(48, 48).alpha(), 0);
        QVERIFY(image.pixelColor(48, 8).red() > 200);
    }
    void componentsLayOutPaintAndFit() {
        Deck deck;
        deck.editSource(
            "---\ncolor_background: \"#202020\"\ncolor_foreground: \"#eeeeee\"\n---\n\n"
            "<Split ratio=\"1:3\">\n<Panel fill=\"#ff0000\">\n# Left\n</Panel>\n<Panel "
            "fill=\"#0000ff\"/>\n</Split>\n\n---\n\n"
            "<Background band=\"bottom\" size=\"25%\" fill=\"#00ff00\"/>\n# Title\n\n---\n\n"
            "# Packed\n\n<Column>\n" +
            QString("- An item that takes a whole line of the slide\n").repeated(60) +
            "</Column>\n\n---\n\n"
            "# Roomy\n\n<Row>\n<Stat value=\"42\" label=\"Answer\"/>\n</Row>\n");
        QCOMPARE(deck.count(), 4);
        const QImage split = renderSlide(deck, 0);
        QVERIFY(nearColor(split.pixelColor(240, 1000), QColor("#ff0000"), 2));
        QVERIFY(nearColor(split.pixelColor(1000, 1000), QColor("#0000ff"), 2));
        // The title in the red panel switched to a color that reads on red.
        bool light = false;
        for (int y = 400; y < 680 && !light; ++y)
            for (int x = 72; x < 470 && !light; ++x)
                light = split.pixelColor(x, y).lightness() > 200;
        QVERIFY(light);
        const QImage band = renderSlide(deck, 1);
        QVERIFY(nearColor(band.pixelColor(960, 1060), QColor("#00ff00"), 2));
        QVERIFY(nearColor(band.pixelColor(960, 600), QColor("#202020"), 2));
        QString packed, roomy;
        renderSlide(deck, 2, &packed);
        QVERIFY2(packed.contains("shrinks") || packed.contains("16px"), qPrintable(packed));
        renderSlide(deck, 3, &roomy);
        QVERIFY2(roomy.isEmpty(), qPrintable(roomy));
        QVERIFY(deck.slide(3).contains("<Stat")); // Nothing rewrote the source.
    }
    void templatesExpandPropsSlotsAndFrames() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("templates/brand/images"));
        write(dir.filePath("templates/brand/template.md"),
              "---\ncolor_accent: \"#123456\"\ncolor_brand: \"#ff8800\"\nframe: Frame\nmargin: "
              "\"50 60\"\n---\n\n"
              "<Define name=\"Frame\">\n<Place at=\"bottom\" inset=\"0\" height=\"12\" "
              "fill=\"#00ff00\"/>\n"
              "<Place at=\"bottom-right\"><Text "
              "size=\"xs\">{page}/{pages}</Text></Place>\n{children}\n</Define>\n\n"
              "<Define name=\"Hero\" title=\"Untitled\" eyebrow=\"\" frame=\"none\">\n<Background "
              "fill=\"brand\"/>\n"
              "<Eyebrow>{eyebrow}</Eyebrow>\n# "
              "{title}\n{children}\n<Card>\n{aside}\n</Card>\n</Define>\n\n"
              "<Define name=\"Card\">\nShadowing a built-in is refused.\n</Define>\n");
        write(dir.filePath("talk.md"),
              "---\ntitle: Talk\ntemplate: brand\n---\n\n# Plain\n\n---\n\n"
              "<Hero title=\"Hi\">\nBody text\n<Slot name=\"aside\">\nAside "
              "text\n</Slot>\n</Hero>\n\n---\n\n"
              "<!-- hype: frame=\"none\" -->\n# No frame\n\n---\n\n<Hero "
              "titel=\"x\"/>\n\n---\n\n<Hero>\n<Slot name=\"sidebar\">\nx\n</Slot>\n</Hero>\n");
        Deck deck;
        QVERIFY(deck.loadPath(dir.filePath("talk.md"), false));
        const QVariantMap palette = deck.palette();
        QCOMPARE(palette["accent"].toString(), QString("#123456"));
        QCOMPARE(palette["brand"].toString(), QString("#ff8800"));
        QVERIFY(palette["template_error"].toString().contains("built-in"));
        QVERIFY(isComposedSlide(deck.slide(0), palette)); // The frame applies to plain slides.
        QCOMPARE(deck.slidePalette(1)["page"].toInt(), 2);
        QCOMPARE(deck.slidePalette(1)["pages"].toInt(), 5);
        QCOMPARE(slideProblems(deck.slide(1), deck.baseDir(), deck.slidePalette(1)), QStringList());
        QVERIFY(slideProblems(deck.slide(3), deck.baseDir(), deck.slidePalette(3))
                    .join(" ")
                    .contains("did you mean title"));
        QVERIFY(slideProblems(deck.slide(4), deck.baseDir(), deck.slidePalette(4))
                    .join(" ")
                    .contains("no slot “sidebar”"));
        const QImage framed = renderSlide(deck, 0);
        QVERIFY(nearColor(framed.pixelColor(960, 1075), QColor("#00ff00"), 2));
        const QImage hero =
            renderSlide(deck, 1); // Hero chooses no frame and paints its own background.
        QVERIFY(nearColor(hero.pixelColor(960, 1075), QColor("#ff8800"), 2));
        const QImage bare = renderSlide(deck, 2);
        QVERIFY(!nearColor(bare.pixelColor(960, 1075), QColor("#00ff00"), 30));
        // Editing the template file reaches the open presentation.
        write(dir.filePath("templates/brand/template.md"),
              "---\ncolor_accent: \"#654321\"\n---\n\n<Define name=\"Hero\" title=\"\">\n# "
              "{title}\n</Define>\n");
        QFile touched(dir.filePath("templates/brand/template.md"));
        QVERIFY(touched.open(QIODevice::ReadWrite));
        QVERIFY(touched.setFileTime(QDateTime::currentDateTime().addSecs(5),
                                    QFileDevice::FileModificationTime));
        touched.close();
        QTRY_COMPARE(deck.palette()["accent"].toString(), QString("#654321"));
        QVERIFY(!isComposedSlide(deck.slide(0), deck.palette())); // No frame any more.
    }
    // A presentation moved to another template names what its old one had. Its slides still
    // draw and say what they drew without; a name no template has is an error as before.
    void slidesDrawThroughWhatAnotherTemplateHad() {
        QTemporaryDir dir;
        // Only the templates written here are within reach, not this machine's library.
        const bool hadData = qEnvironmentVariableIsSet("XDG_DATA_HOME");
        const QByteArray oldData = qgetenv("XDG_DATA_HOME");
        qputenv("XDG_DATA_HOME", dir.filePath("data").toUtf8());
        const auto restore = qScopeGuard(
            [&] { hadData ? qputenv("XDG_DATA_HOME", oldData) : qunsetenv("XDG_DATA_HOME"); });
        QVERIFY(QDir(dir.path()).mkpath("templates/studio") &&
                QDir(dir.path()).mkpath("templates/plain"));
        write(dir.filePath("templates/studio/template.md"),
              "---\ncolor_coral: \"#f97362\"\n---\n\n"
              "<Define name=\"Wordmark\">\n<Text>Omacom</Text>\n{children}\n</Define>\n\n"
              "<Define name=\"Section\" number=\"\">\n# {number} {children}\n{aside}\n</Define>\n");
        write(
            dir.filePath("templates/plain/template.md"),
            "---\ncolor_background: \"#ffffff\"\ncolor_foreground: \"#000000\"\ncolor_red: "
            "\"#ff0000\"\n"
            "color_blue: \"#0000ff\"\n---\n\n<Define name=\"Section\">\n# {children}\n</Define>\n");
        const QString slides =
            "<Wordmark>\n# Kept words\n</Wordmark>\n\n---\n\n"
            "<Section number=\"01\">\nWhere we are\n<Slot name=\"aside\">\nAside "
            "words\n</Slot>\n</Section>\n\n"
            "---\n\n<Background fill=\"coral\"/>\n\n---\n\n<Wordmrak/>\n\n---\n\n"
            "<Section nmber=\"1\">x</Section>\n\n---\n\n<Background fill=\"corall\"/>\n";
        auto errors = [](const Deck &deck, int i) {
            return slideProblems(deck.slide(i), deck.baseDir(), deck.slidePalette(i)).join("\n");
        };
        auto warnings = [](const Deck &deck, int i) {
            return slideWarnings(deck.slide(i), deck.baseDir(), deck.slidePalette(i)).join("\n");
        };
        write(dir.filePath("talk.md"), "---\ntemplate: studio\n---\n\n" + slides);
        Deck written;
        QVERIFY(written.loadPath(dir.filePath("talk.md"), false));
        for (int i = 0; i < 3; ++i) {
            QCOMPARE(errors(written, i), QString());
            QCOMPARE(warnings(written, i), QString());
        }
        QVERIFY(nearColor(renderSlide(written, 2).pixelColor(960, 540), QColor("#f97362"), 2));

        write(dir.filePath("moved.md"), "---\ntemplate: plain\n---\n\n" + slides);
        Deck moved;
        QVERIFY(moved.loadPath(dir.filePath("moved.md"), false));
        // A component only the other template has: what it holds is drawn without it.
        QCOMPARE(errors(moved, 0), QString());
        QVERIFY(
            warnings(moved, 0).contains("<Wordmark> on slide line 2 belongs to another template"));
        write(dir.filePath("bare.md"), "---\ntemplate: plain\n---\n\n<Wordmark>\n</Wordmark>\n");
        Deck bare;
        QVERIFY(bare.loadPath(dir.filePath("bare.md"), false));
        QVERIFY(renderSlide(moved, 0) != renderSlide(bare, 0));
        // A prop and a slot this template's component of the same name lacks.
        QCOMPARE(errors(moved, 1), QString());
        QVERIFY(warnings(moved, 1).contains("no prop “number” in this template"));
        QVERIFY(warnings(moved, 1).contains("no slot “aside” in this template"));
        write(dir.filePath("joined.md"),
              "---\ntemplate: plain\n---\n\n<Section>\nWhere we are\n\nAside words\n</Section>\n");
        Deck joined;
        QVERIFY(joined.loadPath(dir.filePath("joined.md"), false));
        QCOMPARE(renderSlide(moved, 1), renderSlide(joined, 0));
        // A color word this template has no color named for: its nearest, with nothing to report.
        QCOMPARE(errors(moved, 2), QString());
        QCOMPARE(warnings(moved, 2), QString());
        QVERIFY(nearColor(renderSlide(moved, 2).pixelColor(960, 540), QColor("#ff0000"), 2));
        // Names no template has are slips, and stay errors.
        QVERIFY(errors(moved, 3).contains("Unknown component <Wordmrak>"));
        QVERIFY(errors(moved, 4).contains("no prop “nmber”"));
        QVERIFY(errors(moved, 5).contains("unknown color “corall”"));
        QCOMPARE(warnings(moved, 3) + warnings(moved, 4) + warnings(moved, 5), QString());
    }
    void ganttLanesShareRowsAndPointOnward() {
        Deck deck;
        const QString table = "| Task | Start | End | Lane |\n| --- | --- | --- | --- |\n"
                              "| A | 1 | 5 | One |\n| B | 6 | 10 | One |\n| C | 3 | 8 | One |\n"
                              "| D | 11 | → | Two |\n";
        deck.editSource("---\ncolor_background: \"#ffffff\"\ncolor_foreground: \"#111111\"\n---\n\n"
                        "<Split>\n<Panel pad=\"0\">\n<Gantt groups=\"lanes\" axis=\"bottom\" "
                        "lane-width=\"20%\" lane-fill=\"#000000\" radius=\"0\" start=\"1\" "
                        "periods=\"First: 10; Second: 20\" colors=\"#ff0000, #0000ff\" grow>\n" +
                        table + "</Gantt>\n</Panel>\n</Split>\n");
        QCOMPARE(slideProblems(deck.slide(0), deck.baseDir(), deck.slidePalette(0)).join("\n"),
                 QString());
        const QImage chart = renderSlide(deck, 0);
        // Where a column of the picture crosses bars of one color: the top and bottom of each.
        auto bars = [&](int x, const QColor &color) {
            QVector<QPoint> runs;
            int top = -1;
            for (int y = 0; y < chart.height(); ++y) {
                const bool on = nearColor(chart.pixelColor(x, y), color, 2);
                if (on && top < 0)
                    top = y;
                if (!on && top >= 0) {
                    runs << QPoint(top, y);
                    top = -1;
                }
            }
            return runs;
        };
        const QColor red("#ff0000"), blue("#0000ff");
        // The lanes are named in their own column, here white on black.
        QVERIFY(nearColor(chart.pixelColor(20, 20), QColor("#000000"), 2));
        bool named = false;
        for (int y = 0; y < 600 && !named; ++y)
            for (int x = 0; x < 384 && !named; ++x)
                named = chart.pixelColor(x, y).lightness() > 220;
        QVERIFY(named);
        // A and B follow one another, so they share a row; C overlaps both and takes the next.
        const QVector<QPoint> a = bars(450, red), b = bars(1050, red), both = bars(870, red);
        QCOMPARE(a.size(), 1);
        QCOMPARE(b.size(), 1);
        QCOMPARE(a, b);
        QCOMPARE(both.size(), 2);
        QCOMPARE(both.first(), b.first());
        QVERIFY(both.last().x() > b.first().y());
        // D has no end: it runs to the edge of the chart, narrowing to a point there.
        const QVector<QPoint> body = bars(1500, blue), point = bars(1915, blue);
        QCOMPARE(body.size(), 1);
        QCOMPARE(point.size(), 1);
        QVERIFY(point.first().y() - point.first().x() < (body.first().y() - body.first().x()) / 2);
        QVERIFY(bars(700, blue).isEmpty());
        // The second lane sits below the first, and the axis below them both.
        QVERIFY(body.first().x() > both.last().y());
        QVERIFY(body.first().y() < chart.height() - 40);
        auto problems = [&](const QString &props) {
            return slideProblems("<Gantt " + props + ">\n" + table + "</Gantt>", deck.baseDir(),
                                 deck.slidePalette(0))
                .join("\n");
        };
        QCOMPARE(problems("groups=\"lanes\" label-tone=\"white\" periods=\"Now: 10; Next: 20\""),
                 QString());
        QVERIFY(problems("periods=\"Soon\"").contains("can't read the period “Soon”"));
        QVERIFY(
            problems("periods=\"Now: 10; Then: 5\"").contains("can't read the period “Then: 5”"));
        QVERIFY(problems("axis=\"left\"").contains("axis"));
        QVERIFY(problems("start=\"2026-13\"").contains("axis start “2026-13”"));
        QVERIFY(problems("end=\"2026-14\"").contains("axis end “2026-14”"));
        QVERIFY(problems("lane-fill=\"blak\"").contains("unknown color “blak”"));
    }
    void slotsClosedOnTheirLineKeepWhatFollows() {
        Deck deck;
        const QString pair = "<Define name=\"Pair\">\n<Row>\n<Column>\n{children}\n</Column>\n"
                             "<Column>\n{aside}\n</Column>\n</Row>\n</Define>\n\n";
        deck.editSource(
            "---\ncolor_background: \"#ffffff\"\ncolor_foreground: \"#111111\"\n---\n\n" + pair +
            "---\n\n<Pair>\n<Slot name=\"aside\">Note</Slot>\nAfter the slot\n</Pair>\n\n---\n\n"
            "<Pair>\n<Slot name=\"aside\">\nNote\n</Slot>\nAfter the slot\n</Pair>\n\n---\n\n"
            "<Pair>\n<Slot name=\"aside\">Note</Slot>\n</Pair>\n");
        QCOMPARE(deck.count(), 4);
        for (int i = 1; i < 4; ++i)
            QCOMPARE(slideProblems(deck.slide(i), deck.baseDir(), deck.slidePalette(i)),
                     QStringList());
        // The line after a one-line slot is drawn, as it is after a slot that takes several.
        QCOMPARE(renderSlide(deck, 1), renderSlide(deck, 2));
        QVERIFY(renderSlide(deck, 1) != renderSlide(deck, 3));
    }
    void placingAnImageLeavesItsLayoutBehind() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.path() + "/images"));
        QImage picture(100, 100, QImage::Format_RGB32);
        picture.fill(Qt::red);
        QVERIFY(picture.save(dir.path() + "/images/logo.png"));
        Deck deck;
        QVERIFY(deck.savePath(dir.path() + "/talk.md"));
        deck.editSource("# Headline\n\n![](logo.png)\n");
        deck.setMediaMode("split");
        QVERIFY(deck.slide(0).contains("layout=split"));
        // A corner under Place replaces the layout, which a placed image cannot have.
        deck.setMediaPosition("bottom-right");
        QVERIFY2(!deck.slide(0).contains("layout"), qPrintable(deck.slide(0)));
        QVERIFY(parseMedia(deck.slide(0), deck.baseDir()).placed());
        QCOMPARE(slideProblems(deck.slide(0), deck.baseDir(), deck.slidePalette(0)), QStringList());
    }
    void galleryPicturesAreInTheRenderId() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.path() + "/images"));
        QImage picture(100, 100, QImage::Format_RGB32);
        picture.fill(Qt::red);
        QVERIFY(picture.save(dir.path() + "/images/first.png"));
        QVERIFY(picture.save(dir.path() + "/images/second.png"));
        Deck deck;
        QVERIFY(deck.savePath(dir.path() + "/talk.md"));
        deck.editSlide("<!-- hype: layout=\"gallery\" -->\n# Our teams\n## First\n![](first.png)\n"
                       "## Second\n![](second.png)\n");
        const QString before = deck.renderId(0);
        // Replacing the second picture, which is no slide's one picture, redraws the slide.
        picture = QImage(60, 120, QImage::Format_RGB32);
        picture.fill(Qt::blue);
        QVERIFY(picture.save(dir.path() + "/images/second.png"));
        QFile touched(dir.path() + "/images/second.png");
        QVERIFY(touched.open(QIODevice::ReadWrite));
        QVERIFY(touched.setFileTime(QDateTime::currentDateTime().addSecs(10),
                                    QFileDevice::FileModificationTime));
        touched.close();
        QTest::qWait(1100); // Render ids are reused for a second.
        QVERIFY(deck.renderId(0) != before);
    }
    void definitionsOutliveManyOtherTemplates() {
        Deck deck;
        deck.editSource("<Define name=\"Mark\">\n**{children}**\n</Define>\n\n<Mark>Kept</Mark>\n");
        QCOMPARE(slideProblems(deck.slide(0), deck.baseDir(), deck.slidePalette(0)), QStringList());
        // Only recent definitions are held; a presentation left open while many other
        // templates were looked at still finds its own.
        for (int i = 0; i < 80; ++i)
            rememberTemplate(QString("<Define name=\"Other%1\">\n{children}\n</Define>\n").arg(i));
        QCOMPARE(slideProblems(deck.slide(0), deck.baseDir(), deck.slidePalette(0)), QStringList());
    }
    void replacingATemplateThatFailsKeepsTheOldOne() {
        QTemporaryDir dir;
        const bool had = qEnvironmentVariableIsSet("XDG_DATA_HOME");
        const QByteArray old = qgetenv("XDG_DATA_HOME");
        qputenv("XDG_DATA_HOME", dir.filePath("data").toUtf8());
        const auto restore = qScopeGuard(
            [had, old] { had ? qputenv("XDG_DATA_HOME", old) : qunsetenv("XDG_DATA_HOME"); });
        QVERIFY(QDir(dir.path()).mkpath("brand/images") && QDir(dir.path()).mkpath("pitch"));
        write(dir.filePath("brand/images/mark.png"), "picture");
        write(dir.filePath("brand/presentation.md"), "---\ntitle: Brand\n---\n\n# The brand\n");
        const QString library = templates::libraryDirectory();
        QString saved;
        QCOMPARE(
            templates::save(dir.filePath("brand/presentation.md"), "brand", true, false, &saved),
            QString());
        // A presentation built on the template cannot become it, and trying leaves it alone.
        write(dir.filePath("pitch/presentation.md"), "---\ntemplate: brand\n---\n\n# A pitch\n");
        QVERIFY(templates::save(dir.filePath("pitch/presentation.md"), "brand", true, true, &saved)
                    .contains("build on itself"));
        QFile kept(library + "/brand/presentation.md");
        QVERIFY(kept.open(QIODevice::ReadOnly));
        QVERIFY(kept.readAll().contains("# The brand"));
        QVERIFY(QFileInfo::exists(library + "/brand/images/mark.png"));
        // Nothing half-made is left in the library either way.
        QCOMPARE(QDir(library).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot),
                 QStringList{"brand"});
        // A save that stopped half-way, with the old template set aside and a new one half
        // made, is put right by the next save of that name, whatever comes of it.
        QVERIFY(QDir().rename(library + "/brand", library + "/.brand.replaced"));
        QVERIFY(QDir(library).mkpath(".brand.saving-abc123/images"));
        const QString otherStaging = ".brand.saving-child.saving-def456";
        QVERIFY(QDir(library).mkpath(otherStaging));
        QVERIFY(templates::save(dir.filePath("pitch/presentation.md"), "brand", true, true, &saved)
                    .contains("build on itself"));
        QCOMPARE(QDir(library).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot),
                 QStringList({otherStaging, "brand"}));
        QVERIFY(QFileInfo::exists(library + "/brand/images/mark.png"));
        // A picture that cannot be copied fails the save rather than making a template without it.
        QVERIFY(QDir(dir.path()).mkpath("locked/images"));
        write(dir.filePath("locked/presentation.md"), "# Locked\n");
        write(dir.filePath("locked/images/secret.png"), "picture");
        QVERIFY(QFile::setPermissions(dir.filePath("locked/images/secret.png"), {}));
        // Root reads every file, so there the copy cannot fail this way.
        if (!QFile(dir.filePath("locked/images/secret.png")).open(QIODevice::ReadOnly)) {
            QVERIFY(templates::save(dir.filePath("locked/presentation.md"), "locked", true, false,
                                    &saved)
                        .contains("Could not copy"));
            QCOMPARE(
                QDir(library).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot),
                QStringList({otherStaging, "brand"}));
        }
    }
    void exportWorkersKeepTheSnapshotTheyAreGiven() {
        QTemporaryDir dir;
        write(dir.filePath("kit.md"), "<Define name=\"Stamp\" tone=\"\">\n{children}\n</Define>\n");
        // What other templates define travels as words, and is taken up under the same id.
        const QString id = rememberVocabulary({dir.filePath("kit.md")});
        const QJsonObject words = vocabularyWords(id);
        QVERIFY(words.value("Stamp").toArray().contains("tone"));
        // In the process that exports, nothing has been read: here, as if long forgotten.
        for (int i = 0; i < 80; ++i)
            rememberVocabulary({dir.filePath(QString("none-%1.md").arg(i))});
        QVERIFY(!remembers(QVariantMap{{"vocabulary_id", id}}));
        const QString source = "<Stamp tone=\"red\">\nHello\n</Stamp>\n";
        Deck editor;
        editor.editSource(source);
        QVariantMap palette = editor.palette();
        palette["vocabulary_id"] = id;
        palette["background"] = "#123456"; // Not what the files on disk would give.
        write(dir.filePath("snapshot.json"),
              QString::fromUtf8(
                  QJsonDocument(QJsonObject{{"source", source},
                                            {"path", dir.filePath("talk.md")},
                                            {"palette", QJsonObject::fromVariantMap(palette)},
                                            {"template", ""},
                                            {"template_text", ""},
                                            {"vocabulary", words},
                                            {"fonts", QJsonArray()}})
                      .toJson()));
        Deck worker;
        QVERIFY2(worker.loadExportSnapshot(dir.filePath("snapshot.json")),
                 qPrintable(worker.status()));
        // The worker draws with the palette it was handed, and through what the editor knew.
        QCOMPARE(worker.palette().value("background").toString(), QString("#123456"));
        QVERIFY(remembers(worker.palette()));
        QCOMPARE(slideProblems(worker.slide(0), worker.baseDir(), worker.slidePalette(0)),
                 QStringList());
        QVERIFY(slideWarnings(worker.slide(0), worker.baseDir(), worker.slidePalette(0))
                    .join("\n")
                    .contains("belongs to another template"));
    }
    void videosInsideDefinitionsAreTheSlidesVideo() {
        Deck deck;
        deck.editSource("<Define name=\"Demo\" src=\"\">\n<Row>\n<Video src=\"{src}\" "
                        "aspect=\"16:9\" loop/>\n<Text>Beside it</Text>\n</Row>\n</Define>\n\n"
                        "---\n\n<Demo src=\"demo.mp4\"/>\n\n---\n\n<Text>No video here</Text>\n");
        QCOMPARE(deck.count(), 3);
        // The slide's own words name no video; its component brings one.
        QVERIFY(!parseMedia(deck.slide(1), deck.baseDir()).video);
        const Media media = parseMedia(deck.slide(1), deck.baseDir(), deck.slidePalette(1));
        QVERIFY(media.video);
        QCOMPARE(media.file, QString("demo.mp4"));
        QVERIFY(media.loop);
        QVERIFY(media.path.endsWith("/videos/demo.mp4"));
        QVERIFY(!parseMedia(deck.slide(2), deck.baseDir(), deck.slidePalette(2)).video);
        // A definition may name its video by the page: two slides alike play two clips.
        Deck paged;
        paged.editSource("<Define name=\"Clip\">\n<Video src=\"clip{page}.mp4\"/>\n</Define>\n\n"
                         "---\n\n<Clip/>\n\n---\n\n<Clip/>\n");
        QCOMPARE(parseMedia(paged.slide(1), paged.baseDir(), paged.slidePalette(1)).file,
                 QString("clip2.mp4"));
        QCOMPARE(parseMedia(paged.slide(2), paged.baseDir(), paged.slidePalette(2)).file,
                 QString("clip3.mp4"));
        // The frame a presentation names wraps its slides, and may bring the video: with
        // another frame, the same slide plays another clip.
        const QString frames =
            "<Define name=\"Day\">\n<Video src=\"day.mp4\"/>\n{children}\n</Define>\n\n"
            "<Define name=\"Night\">\n<Video src=\"night.mp4\"/>\n{children}\n</Define>\n\n"
            "---\n\n<Text>Words</Text>\n";
        Deck framed;
        framed.editSource("---\nframe: Day\n---\n\n" + frames);
        QCOMPARE(parseMedia(framed.slide(1), framed.baseDir(), framed.slidePalette(1)).file,
                 QString("day.mp4"));
        framed.editSource("---\nframe: Night\n---\n\n" + frames);
        QCOMPARE(parseMedia(framed.slide(1), framed.baseDir(), framed.slidePalette(1)).file,
                 QString("night.mp4"));
        // The window plays each slide's own clip as the selection moves between them.
        paged.select(1);
        QVERIFY(paged.media().value("url").toUrl().path().endsWith("clip2.mp4"));
        paged.select(2);
        QVERIFY(paged.media().value("url").toUrl().path().endsWith("clip3.mp4"));
        // So the window plays it, in the place its layout gives it.
        deck.select(1);
        const QVariantMap shown = deck.media();
        QVERIFY(shown.value("video").toBool());
        const QRectF where = shown.value("rect").toRectF();
        QVERIFY2(where.width() > 400 && where.right() < 1100,
                 qPrintable(QString::number(where.right())));
    }
    void plainPicturesComeFromTheTemplateToo() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("kit/images") && QDir(dir.path()).mkpath("talk/images"));
        QImage picture(400, 400, QImage::Format_RGB32);
        picture.fill(QColor("#00ff00"));
        QVERIFY(picture.save(dir.filePath("kit/images/photo.png")));
        QVERIFY(picture.save(dir.filePath("kit/images/both.png")));
        picture.fill(QColor("#0000ff"));
        QVERIFY(picture.save(dir.filePath("talk/images/both.png")));
        write(dir.filePath("kit/presentation.md"), "# The kit\n\n---\n\n![](photo.png)\n");
        // A slide copied from the template names the template's picture.
        write(dir.filePath("talk/presentation.md"),
              "---\ntemplate: \"../kit/presentation.md\"\ncolor_background: \"#ffffff\"\n---\n\n"
              "![](photo.png)\n\n---\n\n![](both.png)\n\n---\n\n![](nowhere.png)\n");
        Deck deck;
        QVERIFY(deck.loadPath(dir.filePath("talk/presentation.md"), false));
        auto problems = [&](int i) {
            return slideProblems(deck.slide(i), deck.baseDir(), deck.slidePalette(i)).join("\n");
        };
        QCOMPARE(problems(0), QString());
        QCOMPARE(parseMedia(deck.slide(0), deck.baseDir(), deck.slidePalette(0)).path,
                 dir.filePath("kit/images/photo.png"));
        QVERIFY(nearColor(renderSlide(deck, 0).pixelColor(960, 540), QColor("#00ff00"), 2));
        // The presentation's own picture of that name comes first.
        QVERIFY(nearColor(renderSlide(deck, 1).pixelColor(960, 540), QColor("#0000ff"), 2));
        QVERIFY2(problems(2).contains("nowhere.png"), qPrintable(problems(2)));
    }
    void whatLiesOverAComponentVideoIsDrawnOverThePlayer() {
        Deck deck;
        deck.editSource(
            "---\ncolor_background: \"#ffffff\"\ncolor_foreground: \"#111111\"\n---\n\n"
            "<Card fill=\"#00ff00\" pad=\"40\">\n<Video src=\"demo.mp4\" aspect=\"16:9\" "
            "width=\"900\"/>\n</Card>\n"
            "<Place at=\"center\" fill=\"#ff0000\" width=\"200\" height=\"60\"/>\n");
        const QRectF video = componentMediaBox(deck.slide(0), deck.baseDir(), deck.slidePalette(0));
        QVERIFY(video.width() > 600);
        QImage over(1920, 1080, QImage::Format_ARGB32_Premultiplied);
        over.fill(Qt::transparent);
        QPainter painter(&over);
        paintSlide(&painter, over.rect(), deck.slide(0), deck.baseDir(), deck.slidePalette(0),
                   nullptr, true);
        painter.end();
        // Nothing outside the video's box: the still beneath already shows it.
        QCOMPARE(over.pixelColor(5, 5).alpha(), 0);
        QCOMPARE(over.pixelColor(int(video.left()) - 20, int(video.center().y())).alpha(), 0);
        // The card behind the video is cut away, so the player shows through...
        QCOMPARE(over.pixelColor(int(video.left()) + 30, int(video.top()) + 30).alpha(), 0);
        // ...and what was placed over it stays on top.
        QVERIFY(video.contains(QPointF(960, 540)));
        QVERIFY(nearColor(over.pixelColor(960, 540), QColor("#ff0000"), 2));
        QCOMPARE(over.pixelColor(960, 540).alpha(), 255);
        // A slide with no video has nothing to lay over one.
        deck.editSource("<Card fill=\"#00ff00\">\nWords\n</Card>\n");
        over.fill(Qt::transparent);
        QPainter again(&over);
        paintSlide(&again, over.rect(), deck.slide(0), deck.baseDir(), deck.slidePalette(0),
                   nullptr, true);
        again.end();
        QCOMPARE(over.pixelColor(960, 540).alpha(), 0);
    }
    void heldDefinitionsAreNotForgotten() {
        const QVariantMap look{
            {"template_id", rememberTemplate("<Define name=\"Held\">\n{children}\n</Define>\n")}};
        // A preview the window still shows keeps what it draws with, however many
        // templates are looked at after it; once given back, it goes like any other.
        holdLook(look);
        for (int i = 0; i < 80; ++i)
            rememberTemplate(QString("<Define name=\"Later%1\">\n{children}\n</Define>\n").arg(i));
        QVERIFY(remembers(look));
        releaseLook(look);
        for (int i = 0; i < 80; ++i)
            rememberTemplate(QString("<Define name=\"Last%1\">\n{children}\n</Define>\n").arg(i));
        QVERIFY(!remembers(look));
    }
    void presentationsAreTemplatesAndDefineComponents() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("base/images") && QDir(dir.path()).mkpath("kit") &&
                QDir(dir.path()).mkpath("themes/sunset"));
        QImage dot(40, 40, QImage::Format_RGB32);
        dot.fill(QColor("#00ff00"));
        QVERIFY(dot.save(dir.filePath("base/images/dot.png")));
        // A theme only the base template names.
        write(dir.filePath("themes/sunset/colors.toml"),
              "background = \"#203040\"\nforeground = \"#f0f0f0\"\n");
        const bool hadOmarchy = qEnvironmentVariableIsSet("OMARCHY_PATH");
        const QByteArray oldOmarchy = qgetenv("OMARCHY_PATH");
        qputenv("OMARCHY_PATH", dir.path().toUtf8());
        const auto restore = qScopeGuard([&] {
            if (hadOmarchy)
                qputenv("OMARCHY_PATH", oldOmarchy);
            else
                qunsetenv("OMARCHY_PATH");
        });
        const QString base = "---\ntitle: Base\ntheme: sunset\ncolor_accent: "
                             "\"#112233\"\ncolor_brand: \"%1\"\nframe: Frame\n---\n\n"
                             "<Define name=\"Frame\">\n<Place at=\"bottom\" inset=\"0\" "
                             "height=\"12\" fill=\"brand\"/>\n{children}\n</Define>\n\n"
                             "<Define name=\"Dot\">\n<Image src=\"dot.png\" "
                             "height=\"300\"/>\n</Define>\n\n# Base\n\n<Dot/>\n";
        write(dir.filePath("base/presentation.md"), base.arg("#ff8800"));
        // A presentation is a template, and builds on its own; a definition may follow its uses.
        write(dir.filePath("kit/presentation.md"),
              "---\ntitle: Kit\ntemplate: ../base\ncolor_accent: "
              "\"#ea385e\"\n---\n\n<Hero>Hello</Hero>\n\n---\n\n"
              "<Define name=\"Hero\" frame=\"none\">\n<Background fill=\"accent\"/>\n# "
              "{children}\n</Define>\n");
        write(dir.filePath("talk.md"),
              "---\ntitle: Talk\ntemplate: "
              "kit\n---\n\n<Hero>Welcome</Hero>\n\n---\n\n<Said>Words</Said>\n\n---\n\n"
              "<Define name=\"Said\">\n<Background "
              "fill=\"#0000ff\"/>\n{children}\n</Define>\n\n<Dot/>\n");
        Deck deck;
        QVERIFY(deck.loadPath(dir.filePath("talk.md"), false));
        const QVariantMap palette = deck.palette();
        QCOMPARE(palette["accent"].toString(), QString("#ea385e")); // The nearer template wins...
        QCOMPARE(palette["brand"].toString(), QString("#ff8800"));  // ...over the one it builds on,
        QCOMPARE(palette["background"].toString(), QString("#203040")); // which keeps its theme.
        QCOMPARE(palette["template_error"].toString(), QString());
        for (int i = 0; i < deck.count(); ++i)
            QCOMPARE(slideProblems(deck.slide(i), deck.baseDir(), deck.slidePalette(i)),
                     QStringList());
        const QImage hero = renderSlide(deck, 0);
        QVERIFY(nearColor(hero.pixelColor(600, 900), QColor("#ea385e"), 2));
        QVERIFY(!nearColor(hero.pixelColor(960, 1075), QColor("#ff8800"),
                           30));                  // Hero asks for no frame.
        const QImage said = renderSlide(deck, 1); // Defined on a later slide.
        QVERIFY(nearColor(said.pixelColor(600, 600), QColor("#0000ff"), 2));
        QVERIFY(nearColor(said.pixelColor(960, 1075), QColor("#ff8800"), 2));
        // The slide holding a definition shows none of it; the base's picture comes from its
        // folder.
        const QImage defining = renderSlide(deck, 2);
        QVERIFY(nearColor(defining.pixelColor(1500, 600), QColor("#203040"), 2));
        int green = 0;
        for (int y = 0; y < 1080; y += 4)
            for (int x = 0; x < 1920; x += 4)
                green += nearColor(defining.pixelColor(x, y), QColor("#00ff00"), 8);
        QVERIFY2(green > 500, qPrintable(QString::number(green)));
        QVERIFY(!parseMedia(deck.slide(2), deck.baseDir()).text.contains("Define"));

        // Editing a slide leaves the definitions, and so every thumbnail, alone; editing one
        // doesn't.
        const QString id = deck.palette()["template_id"].toString();
        deck.editSource(QString(deck.source()).replace("Words", "Other words"));
        QCOMPARE(deck.palette()["template_id"].toString(), id);
        deck.editSource(QString(deck.source()).replace("#0000ff", "#0000fe"));
        QVERIFY(deck.palette()["template_id"].toString() != id);

        // The exported file draws the same: the worker gets every definition and folder.
        const QString executable = QFINDTESTDATA("../build/hype");
        QVERIFY(!executable.isEmpty());
        Deck exporter(nullptr, executable);
        QVERIFY(exporter.loadPath(dir.filePath("talk.md"), false));
        QSignalSpy finished(&exporter, &Deck::exportFinished);
        exporter.startExport("pdf", dir.filePath("talk.pdf"));
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 15000);
        QVERIFY(finished.last()[0].toBool());
        QPdfDocument pdf;
        QCOMPARE(pdf.load(dir.filePath("talk.pdf")), QPdfDocument::Error::None);
        const QImage page = pdf.render(1, QSize(960, 540));
        QVERIFY(nearColor(page.pixelColor(300, 300), QColor("#0000ff"), 8));
        QVERIFY(nearColor(page.pixelColor(480, 538), QColor("#ff8800"), 16));

        // Editing a template it builds on reaches the open presentation.
        write(dir.filePath("base/presentation.md"), base.arg("#00ffff"));
        QFile touched(dir.filePath("base/presentation.md"));
        QVERIFY(touched.open(QIODevice::ReadWrite));
        QVERIFY(touched.setFileTime(QDateTime::currentDateTime().addSecs(5),
                                    QFileDevice::FileModificationTime));
        touched.close();
        QTRY_COMPARE(deck.palette()["brand"].toString(), QString("#00ffff"));

        // A presentation's own definition wins over its template's.
        write(dir.filePath("own.md"),
              "---\ntemplate: kit/presentation.md\n---\n\n<Hero>Mine</Hero>\n\n"
              "<Define name=\"Hero\" frame=\"none\">\n<Background "
              "fill=\"#00ffff\"/>\n{children}\n</Define>\n");
        Deck own;
        QVERIFY(own.loadPath(dir.filePath("own.md"), false));
        QVERIFY(nearColor(renderSlide(own, 0).pixelColor(600, 600), QColor("#00ffff"), 2));

        // Definitions are checked on the slide they're written on.
        const QStringList bad =
            slideProblems("# Hi\n\n<Define name=\"lower\">\nx\n</Define>\n\n<Define "
                          "name=\"Card\">\nx\n</Define>\n",
                          dir.path(), {});
        QVERIFY2(bad.contains("Slide line 3: <Define> needs name=\"PascalCase\""),
                 qPrintable(bad.join("\n")));
        QVERIFY2(bad.filter("Slide line 7: <Card> is a built-in").size() == 1,
                 qPrintable(bad.join("\n")));
        // A template can't build on the presentation using it, directly or not.
        write(dir.filePath("loop.md"), "---\ntemplate: loop.md\n---\n\n# Loop\n");
        Deck loop;
        QVERIFY(loop.loadPath(dir.filePath("loop.md"), false));
        QVERIFY(loop.palette()["template_error"].toString().contains("builds on itself"));
        write(dir.filePath("kit/presentation.md"), "---\ntemplate: ../talk.md\n---\n\n# Kit\n");
        Deck circle;
        QVERIFY(circle.loadPath(dir.filePath("talk.md"), false));
        QVERIFY(circle.palette()["template_error"].toString().contains("builds on itself"));
    }
    void componentsDrawDiagramsAndMedia() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("images") && QDir(dir.path()).mkpath("videos"));
        for (const auto &[name, color] :
             {std::pair{"red.png", "#ff0000"}, std::pair{"blue.png", "#0000ff"},
              std::pair{"green.png", "#00ff00"}}) {
            QImage image(400, 300, QImage::Format_RGB32);
            image.fill(QColor(color));
            QVERIFY(image.save(dir.filePath(QString("images/") + name)));
        }
        auto problems = [&](const QString &slide) {
            return slideProblems(slide, dir.path()).join("\n");
        };
        // Every new component and prop checks clean when used correctly...
        QCOMPARE(problems("<Tree>\n- ![](red.png) **Avery** Lead\n  - **Blake** Design\n  - "
                          "**Casey** Build\n</Tree>"),
                 QString());
        QCOMPARE(problems("<QR value=\"https://example.com\" label=\"Scan\"/>"), QString());
        QCOMPARE(
            problems(
                "<Collage rows=\"1,2\">\n![](red.png)\n![](blue.png)\n![](green.png)\n</Collage>"),
            QString());
        QCOMPARE(problems("<Venn center-image=\"red.png\">\n- A\n- B\n- C\n- D\n</Venn>"),
                 QString());
        QCOMPARE(problems("<Text rotate=\"-90\" tone=\"gradient\">Turned</Text>"), QString());
        QCOMPARE(problems("<Gantt groups=\"side\">\n| Task | Start | End | Phase |\n| --- | --- | "
                          "--- | --- |\n| A | 1 | 3 | One |\n</Gantt>"),
                 QString());
        QCOMPARE(problems("<Steps hub=\"Shared\">\n- **One**\n- **Two**\n</Steps>"), QString());
        QCOMPARE(
            problems(
                "<Cycle phases=\"Plan, Do\" center-image=\"red.png\">\n- A\n- B\n- C\n</Cycle>"),
            QString());
        // ...and says what is wrong when not.
        QVERIFY(problems("<Venn>\n- A\n- B\n- C\n- D\n- E\n</Venn>").contains("four list items"));
        QVERIFY(problems("<Collage>\n</Collage>").contains("needs images"));
        QVERIFY(
            problems("<Tree>\n- ![](gone.png) **X**\n</Tree>").contains("Missing image: gone.png"));
        QVERIFY(problems("<QR value=\"" + QString(5000, 'x') + "\"/>").contains("too long"));
        QVERIFY(problems("<Video src=\"gone.mp4\"/>").contains("Missing video: gone.mp4"));
        QVERIFY(problems("<Text rotate=\"45\">x</Text>").contains("0, 90, -90"));
        QCOMPARE(problems("<Column>\n<Column>Inner</Column>\n</Column>"), QString());
        QCOMPARE(problems("<Column><Column>Inner</Column></Column>"), QString());
        QCOMPARE(problems("<Column>\n<Column>Inner</Column><!-- note -->\n</Column>"), QString());
        QCOMPARE(problems("<Row>\n    <Column>\n    Inner\n    </Column>\n</Row>"), QString());
        QCOMPARE(problems("<Column>\nType \\<Column> to start.\n</Column>"), QString());
        QCOMPARE(problems("<Column>\nType \\</Column> to finish.\n</Column>"), QString());
        QCOMPARE(problems("<Text>Write \\![](example.png)</Text>"), QString());
        QVERIFY(problems("<Text>Write \\\\![](example.png)</Text>").contains("Missing image: example.png"));
        QVERIFY(problems("# Title {align=center}\n\n![](gone.png)").contains("Missing image: gone.png"));
        QVERIFY(problems("<Gantt>\n| Task | Start | End |\n| --- | --- | --- |\n"
                         "| A | 2026-13 | 2026-12 |\n</Gantt>")
                    .contains("2026-13"));

        Deck deck;
        deck.editSource(
            "---\ncolor_background: \"#ffffff\"\ncolor_foreground: \"#111111\"\n---\n\n"
            "<Collage rows=\"1,2\" gap=\"0\" "
            "radius=\"0\">\n![](red.png)\n![](blue.png)\n![](green.png)\n</Collage>\n\n---\n\n"
            "<QR value=\"https://example.com\" size=\"600\"/>\n\n---\n\n"
            "<Row>\n<Text rotate=\"-90\" size=\"60\">Turned text</Text>\n</Row>\n\n---\n\n"
            "<Text size=\"90\" tone=\"#ff0000 #0000ff\">WWWWWWWWWWWW</Text>\n");
        auto at = [&](int index) {
            Deck copy;
            copy.editSource(deck.source());
            QImage image(1920, 1080, QImage::Format_ARGB32_Premultiplied);
            image.fill(Qt::transparent);
            QPainter painter(&image);
            paintSlide(&painter, image.rect(), copy.slide(index), dir.path(),
                       copy.slidePalette(index));
            return image;
        };
        // The collage fills its area: one picture across the top, two below.
        const QImage collage = at(0);
        QVERIFY(nearColor(collage.pixelColor(960, 250), QColor("#ff0000"), 4));
        QVERIFY(nearColor(collage.pixelColor(400, 850), QColor("#0000ff"), 4));
        QVERIFY(nearColor(collage.pixelColor(1500, 850), QColor("#00ff00"), 4));
        auto draw = [&](const QString &source) {
            QImage image(960, 540, QImage::Format_ARGB32_Premultiplied);
            QPainter painter(&image);
            paintSlide(&painter, image.rect(), source, dir.path(), deck.slidePalette(0));
            return image;
        };
        const QString pictures = "![](red.png)\n![](blue.png)\n![](green.png)\n</Collage>";
        QCOMPARE(draw("<Collage rows=\"3\">\n" + pictures),
                 draw("<Collage rows=\"1,1,1\">\n" + pictures));
        auto countColor = [](const QImage &image, const QColor &color) {
            int pixels = 0;
            for (int y = 0; y < image.height(); ++y)
                for (int x = 0; x < image.width(); ++x)
                    pixels += nearColor(image.pixelColor(x, y), color, 3);
            return pixels;
        };
        QVERIFY(countColor(draw("# Title {align=center}\n\n![](red.png)"), Qt::red) > 100);
        QImage wide(4000, 20, QImage::Format_RGB32);
        wide.fill(Qt::red);
        QVERIFY(wide.save(dir.filePath("images/wide.png")));
        Ctx textContext;
        textContext.base = dir.path();
        auto textWithImage = makeText("![](wide.png)", {}, textContext);
        const QImage embedded =
            textWithImage->resource(QTextDocument::ImageResource, QUrl("wide.png")).value<QImage>();
        QVERIFY(!embedded.isNull());
        QVERIFY(embedded.width() <= 3840);
        QVERIFY(countColor(draw("<Steps bold-tone=\"#ff00cc\">\n- **One** and **two**\n</Steps>"),
                           QColor("#ff00cc")) > 10);
        QImage chart(600, 600, QImage::Format_ARGB32_Premultiplied);
        chart.fill(Qt::white);
        {
            QPainter painter(&chart);
            Ctx c;
            c.palette = deck.slidePalette(0);
            c.p = &painter;
            Node column;
            column.type = "Chart";
            column.props = {{"type", "column"}, {"min", "100"}, {"max", "200"}, {"colors", "#ff0000"}};
            column.text = "| Quarter | Value |\n| --- | --- |\n| First | 150 |";
            column.rect = QRectF(50, 50, 500, 200);
            column.ink = baseInk(c);
            paintDiagram(column, c);
        }
        QVERIFY(countColor(chart.copy(50, 50, 500, 200), Qt::red) > 100);
        QCOMPARE(countColor(chart.copy(0, 250, 600, 350), Qt::red), 0);
        // A QR code has its three finder squares: dark corners inside a white quiet zone.
        const QImage qr = at(1);
        int dark = 0;
        for (int y = 0; y < 1080; y += 4)
            for (int x = 0; x < 1920; x += 4)
                dark += qr.pixelColor(x, y).lightness() < 60;
        QVERIFY(dark > 2000);
        // Turned text is taller than it is wide.
        const QImage turned = at(2);
        QRect ink;
        for (int y = 0; y < 1080; ++y)
            for (int x = 0; x < 1920; ++x)
                if (turned.pixelColor(x, y).lightness() < 100)
                    ink |= QRect(x, y, 1, 1);
        QVERIFY2(ink.height() > ink.width() * 3,
                 qPrintable(QString("%1x%2").arg(ink.width()).arg(ink.height())));
        // Gradient text runs from one color to the other across the line.
        const QImage gradient = at(3);
        QColor left, right;
        for (int x = 0; x < 1920 && !left.isValid(); ++x)
            for (int y = 0; y < 1080; ++y)
                if (gradient.pixelColor(x, y).alpha() > 250 &&
                    gradient.pixelColor(x, y).lightness() < 200) {
                    left = gradient.pixelColor(x, y);
                    break;
                }
        for (int x = 1919; x >= 0 && !right.isValid(); --x)
            for (int y = 0; y < 1080; ++y)
                if (gradient.pixelColor(x, y).alpha() > 250 &&
                    gradient.pixelColor(x, y).lightness() < 200) {
                    right = gradient.pixelColor(x, y);
                    break;
                }
        QVERIFY(left.isValid() && right.isValid());
        QVERIFY2(left.red() > left.blue() && right.blue() > right.red(),
                 qPrintable(left.name() + " " + right.name()));
    }
    void componentVideoPlaysWhereTheLayoutPutsIt() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("videos"));
        QFile video(dir.filePath("videos/demo.mp4"));
        QVERIFY(video.open(QIODevice::WriteOnly));
        video.write("not decoded here");
        video.close();
        const QString slide =
            "<Row>\n<Video src=\"demo.mp4\" aspect=\"16:9\" autoplay=\"false\" loop muted/>\n"
            "<Text>Beside it</Text>\n</Row>\n";
        const Media media = parseMedia(slide, dir.path());
        QVERIFY(media.video);
        QCOMPARE(media.layout, QString("components"));
        QCOMPARE(media.path, dir.filePath("videos/demo.mp4"));
        QVERIFY(!media.autoplay && media.loop && media.muted);
        Deck deck;
        const QRectF box = componentMediaBox(slide, dir.path(), deck.palette());
        QVERIFY2(box.right() < 1000 && box.width() > 400, qPrintable(QString::number(box.width())));
        QVERIFY(qAbs(box.width() / box.height() - 16.0 / 9) < 0.01);
        Media placed = media;
        placed.box = box;
        QCOMPARE(mediaRect(placed), box);
        // New pictures join a component slide as components, not as its single picture.
        write(dir.filePath("talk.md"), "<Logos>\n![](a.png)\n</Logos>\n");
        QVERIFY(deck.loadPath(dir.filePath("talk.md"), false));
        QTemporaryDir source;
        QImage image(10, 10, QImage::Format_RGB32);
        image.fill(Qt::red);
        QVERIFY(image.save(source.filePath("new.png")));
        QVERIFY(deck.importMedia(QUrl::fromLocalFile(source.filePath("new.png"))));
        QVERIFY(deck.slideSource().contains("![](a.png)"));
        QVERIFY(deck.slideSource().contains("<Image src=\"new.png\"/>"));
    }
    void componentLayoutRules() {
        QTemporaryDir dir;
        auto problems = [&](const QString &slide) {
            return slideProblems(slide, dir.path()).join("\n");
        };
        // Tags may follow one another on a line; a typo in the second is still found.
        QVERIFY(problems("<Row>\n<Spacer size=\"10\"/><Crad/>\n</Row>").contains("<Crad>"));
        QCOMPARE(problems("<Column><Spacer size=\"10\"/><Card title=\"x\"/></Column>"), QString());
        Deck deck;
        // A box's height is a minimum: content taller than it doesn't shrink the slide forever.
        QString warning;
        deck.editSource("<Column height=\"100px\">\n" + QString("Line of text\n\n").repeated(6) +
                        "</Column>\n");
        renderSlide(deck, 0, &warning);
        QVERIFY2(warning.isEmpty(), qPrintable(warning));
        // A list item's text on the next line stays under its title.
        const auto items = parseItems("- :star: **Title**\n  Text below");
        QVERIFY(items[0].textBelow);
        QCOMPARE(items[0].text, QString("Text below"));
    }
    void reviewFixesForTemplatesDataAndCaches() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("templates/brand") && QDir(dir.path()).mkpath("images"));
        write(dir.filePath("templates/brand/template.md"),
              "---\nframe: Page\n---\n\n<Define name=\"Page\">\n<Place at=\"bottom\" inset=\"0\" "
              "height=\"8\" fill=\"accent\"/>\n"
              "{children}\n</Define>\n\n<Define name=\"Box\" title=\"\">\n<Card "
              "title=\"{title}\">\n{children}\n</Card>\n</Define>\n");
        write(dir.filePath("talk.md"), "---\ntemplate: brand\n---\n\n# "
                                       "Framed\n\n<Image/>\n\n<Row>\n<Card>\nUnclosed\n</Row>\n\n"
                                       "---\n\n<Box title=\"x\">\n<Icon/>\n</Box>\n");
        Deck deck;
        QVERIFY(deck.loadPath(dir.filePath("talk.md"), false));
        // In a framed slide, the author's lines keep their numbers and their checks; nothing
        // doubles.
        const QStringList framed =
            slideProblems(deck.slide(0), deck.baseDir(), deck.slidePalette(0));
        // A slide's source starts with the blank line after its separator.
        QVERIFY2(framed.contains("<Image> on slide line 4 needs src=\"…\""),
                 qPrintable(framed.join("\n")));
        QCOMPARE(framed.filter("never closed").size(), 1);
        QVERIFY2(framed.filter("never closed").first().contains("slide line 7"),
                 qPrintable(framed.join("\n")));
        // Children passed through a template component are checked like any other content.
        const QStringList boxed =
            slideProblems(deck.slide(1), deck.baseDir(), deck.slidePalette(1));
        QVERIFY2(boxed.contains("<Icon> on slide line 3 needs name=\"…\""),
                 qPrintable(boxed.join("\n")));
        // The palette names the template by id instead of carrying its text.
        const QString id = deck.palette()["template_id"].toString();
        QCOMPARE(id.size(), 40);
        QVERIFY(!deck.palette().contains("template_defs"));
        QVERIFY(deck.renderId(0).size() < 2000);

        // Words after a number are units, not scales.
        bool ok = false;
        QCOMPARE(parseNumber("3 months", &ok), 3.0);
        QVERIFY(ok);
        QCOMPARE(parseNumber("12kg"), 12.0);
        QCOMPARE(parseNumber("5 boxes"), 5.0);
        QCOMPARE(parseNumber("$1.2M"), 1.2e6);
        QCOMPARE(parseNumber("40 k"), 40e3);
        QCOMPARE(parseNumber("2.5 billion"), 2.5e9);
        parseNumber("FY26", &ok);
        QVERIFY(!ok);

        // Prose with angle brackets stays prose.
        QVERIFY(!hasComponents("<Enter> submits the form"));
        QVERIFY(!hasComponents("# Generics\n\n<T> is the element type"));
        QVERIFY(hasComponents("<Crad/>"));
        QVERIFY(hasComponents("<Crad title=\"x\">"));
        QVERIFY(hasComponents("<Hero>\nHi\n</Hero>"));

        // A replaced picture changes the slide's render id.
        QImage image(40, 20, QImage::Format_RGB32);
        image.fill(Qt::red);
        QVERIFY(image.save(dir.filePath("images/photo.png")));
        write(dir.filePath("pic.md"), "<Image src=\"photo.png\"/>\n");
        Deck pictures;
        QVERIFY(pictures.loadPath(dir.filePath("pic.md"), false));
        const QString before = pictures.renderId(0);
        image = QImage(20, 40, QImage::Format_RGB32);
        image.fill(Qt::blue);
        QVERIFY(image.save(dir.filePath("images/photo.png")));
        QFile touched(dir.filePath("images/photo.png"));
        QVERIFY(touched.open(QIODevice::ReadWrite));
        QVERIFY(touched.setFileTime(QDateTime::currentDateTime().addSecs(10),
                                    QFileDevice::FileModificationTime));
        touched.close();
        QTest::qWait(1100); // Render ids are reused for a second.
        QVERIFY(pictures.renderId(0) != before);

        // A template created after the presentation was opened is picked up.
        write(dir.filePath("late.md"), "---\ntemplate: later\n---\n\n# Hello\n");
        Deck late;
        QVERIFY(late.loadPath(dir.filePath("late.md"), false));
        QVERIFY(!late.palette()["template_error"].toString().isEmpty());
        QVERIFY(QDir(dir.path()).mkpath("templates/later"));
        write(dir.filePath("templates/later/template.md"), "---\ncolor_accent: \"#abcdef\"\n---\n");
        QTRY_COMPARE(late.palette()["accent"].toString(), QString("#abcdef"));
        QVERIFY(late.palette()["template_error"].toString().isEmpty());
    }
    void templateLibraryLinksCopiesAndStarterSlides() {
        QTemporaryDir dir;
        // Hype's data, the desktop's theme and the presentations all live in the test's folder.
        auto setEnv = [](const char *name, const QByteArray &value) {
            const bool had = qEnvironmentVariableIsSet(name);
            const QByteArray old = qgetenv(name);
            qputenv(name, value);
            return qScopeGuard([name, had, old] { had ? qputenv(name, old) : qunsetenv(name); });
        };
        const auto data = setEnv("XDG_DATA_HOME", dir.filePath("data").toUtf8());
        const auto state = setEnv("XDG_STATE_HOME", dir.filePath("state").toUtf8());
        QVERIFY(QDir(dir.path()).mkpath("kit/images") &&
                QDir(dir.path()).mkpath("kit/templates/base") && QDir(dir.path()).mkpath("talk"));
        QImage dot(40, 40, QImage::Format_RGB32);
        dot.fill(QColor("#00ff00"));
        QVERIFY(dot.save(dir.filePath("kit/images/dot.png")));
        write(dir.filePath("kit/templates/base/template.md"),
              "---\ncolor_brand: \"#ff8800\"\n---\n");
        const QString kit =
            "---\ntitle: Kit\ntemplate: base\ncolor_accent: \"%1\"\n---\n\n"
            "<Define name=\"Dot\">\n<Image src=\"dot.png\" height=\"300\"/>\n</Define>\n\n"
            "<Define name=\"Hero\" frame=\"none\">\n<Background fill=\"accent\"/>\n# "
            "{children}\n</Define>\n\n"
            "---\n\n<Hero>Hello there</Hero>\n\n---\n\n# Spots\n\n<Dot/>\n";
        write(dir.filePath("kit/presentation.md"), kit.arg("#112233"));
        const QString library = templates::libraryDirectory();
        QCOMPARE(library, dir.filePath("data") + "/hype/templates");

        // A link follows the presentation; its pictures come from beside the file it follows.
        QString saved;
        QCOMPARE(templates::save(dir.filePath("kit/presentation.md"), "", false, false, &saved),
                 QString());
        QCOMPARE(saved, library + "/kit");
        QVERIFY(QFileInfo(library + "/kit/presentation.md").isSymLink());
        QVERIFY(templates::save(dir.filePath("kit/presentation.md"), "kit", false, false, &saved)
                    .contains("already exists"));
        QCOMPARE(templates::save(dir.filePath("kit/presentation.md"), "kit", false, true, &saved),
                 QString());
        QVERIFY(templates::save(dir.filePath("kit/presentation.md"), "../x", false, false, &saved)
                    .contains("Name the template"));
        // A copy keeps it as it was, and names the template it found beside it by path.
        QCOMPARE(
            templates::save(dir.filePath("kit/presentation.md"), "frozen", true, false, &saved),
            QString());
        QVERIFY(QFileInfo::exists(library + "/frozen/images/dot.png"));
        QFile copied(library + "/frozen/presentation.md");
        QVERIFY(copied.open(QIODevice::ReadOnly));
        QVERIFY(
            QString::fromUtf8(copied.readAll())
                .contains("template: \"" + dir.filePath("kit/templates/base/template.md") + "\""));
        copied.close();
        write(dir.filePath("kit/presentation.md"), kit.arg("#445566"));

        const auto found = templates::available(dir.filePath("talk"));
        QStringList names;
        for (const auto &entry : found)
            names << entry.name + ":" + entry.where;
        QCOMPARE(names, QStringList({"frozen:library", "kit:library", "omarchy:built-in"}));
        QCOMPARE(found[1].linked,
                 QFileInfo(dir.filePath("kit/presentation.md")).canonicalFilePath());
        QCOMPARE(found[1].components, QStringList({"Dot", "Hero"}));
        QCOMPARE(found[1].slides,
                 2); // The slide holding only definitions offers nothing to start from.
        QCOMPARE(found[1].buildsOn, QString("base"));

        // A presentation names them like any template.
        write(dir.filePath("talk/presentation.md"),
              "---\ntitle: Talk\ntheme: tokyo-night\ncolor_background: \"#000000\"\nfont: "
              "\"Serif\"\ntemplate: frozen\n---\n\n# One\n\n---\n\n<Dot/>\n");
        Deck deck;
        QVERIFY(deck.loadPath(dir.filePath("talk/presentation.md"), false));
        QCOMPARE(deck.palette()["template_error"].toString(), QString());
        QCOMPARE(deck.palette()["brand"].toString(), QString("#ff8800"));
        QCOMPARE(deck.palette()["background"].toString(),
                 QString("#000000")); // Its own colors win.
        deck.chooseTemplate("kit");
        QCOMPARE(deck.templateName(), QString("kit"));
        QVERIFY(!deck.source().contains("color_background") && !deck.source().contains("theme:") &&
                !deck.source().contains("font:"));
        QCOMPARE(deck.palette()["accent"].toString(), QString("#445566"));
        QCOMPARE(deck.palette()["brand"].toString(), QString("#ff8800"));
        QCOMPARE(slideProblems(deck.slide(1), deck.baseDir(), deck.slidePalette(1)), QStringList());
        int green = 0;
        const QImage spots = renderSlide(deck, 1);
        for (int y = 0; y < 1080; y += 8)
            for (int x = 0; x < 1920; x += 8)
                green += nearColor(spots.pixelColor(x, y), QColor("#00ff00"), 8);
        QVERIFY2(green > 100, qPrintable(QString::number(green)));

        // The template's slides start new ones, without its definitions.
        const QVariantList starters = deck.templateSlides();
        QCOMPARE(starters.size(), 2);
        QCOMPARE(starters[0].toMap()["label"].toString(), QString("Hero · Hello there"));
        QCOMPARE(starters[1].toMap()["label"].toString(), QString("Dot · Spots"));
        dot = QImage(60, 40, QImage::Format_RGB32);
        dot.fill(Qt::blue);
        QVERIFY(dot.save(dir.filePath("kit/images/dot.png")));
        QVERIFY(deck.templateSlides()[1].toMap()["preview"] != starters[1].toMap()["preview"]);
        QCOMPARE(templates::slideLabel("<Card title=\"x\">\nWords\n</Card>"), QString("Words"));
        QCOMPARE(templates::slideLabel("<Profile image=\"a.png\" name=\"Avery  \nChen\" "
                                       "title=\"Founder\">\nBio\n</Profile>"),
                 QString("Profile · Avery Chen"));
        QCOMPARE(templates::slideLabel("<!-- note -->\n<Eyebrow>Proof</Eyebrow>\n<Stat "
                                       "value=\"5x\"/>\n\n- **First** point"),
                 QString("Proof"));
        deck.select(0);
        deck.addTemplateSlide(0);
        QCOMPARE(deck.count(), 3);
        QCOMPARE(deck.selected(), 1);
        QCOMPARE(deck.slideText(), QString("<Hero>Hello there</Hero>"));
        QVERIFY(nearColor(renderSlide(deck, 1).pixelColor(600, 900), QColor("#445566"), 2));
        // The look picker previews each template as a presentation built on it starts.
        const QVariantList choices = deck.templates();
        QCOMPARE(choices.size(), 3);
        QVERIFY(choices[1].toMap()["current"].toBool());
        Thumbnails thumbnails(&deck);
        QSize size;
        const QImage preview = thumbnails.requestImage(choices[1].toMap()["preview"].toString(),
                                                       &size, QSize(192, 108));
        QVERIFY(nearColor(preview.pixelColor(60, 90), QColor("#445566"), 3));
        deck.chooseTemplate("");
        QVERIFY(!deck.source().contains("template:"));

        // A presentation's definitions survive edits that move or add slides.
        Deck own;
        own.editSource("<Define name=\"Mark\">\n<Background fill=\"#ff00ff\"/>\n</Define>\n\n# "
                       "A\n\n---\n\n<Mark/>\n");
        own.select(0);
        own.addSlide();
        own.moveSlide(2, 1);
        QVERIFY2(nearColor(renderSlide(own, 1).pixelColor(600, 600), QColor("#ff00ff"), 2),
                 qPrintable(own.source()));

        // Saving from the editor needs a file, and refuses a template that would build on itself.
        QVERIFY(own.saveAsTemplate("own", false, false).contains("Save the presentation first"));
        write(dir.filePath("loopy.md"), "---\ntemplate: loopy\n---\n\n# Loop\n");
        Deck loopy;
        QVERIFY(loopy.loadPath(dir.filePath("loopy.md"), false));
        QVERIFY(loopy.saveAsTemplate("loopy", false, false).contains("build on itself"));
        QVERIFY(!QFileInfo::exists(library + "/loopy"));
        QCOMPARE(loopy.saveAsTemplate("loop-copy", true, false), QString());

        // Removing a link leaves the presentation it followed.
        QString removed;
        QCOMPARE(templates::remove("kit", &removed), QString());
        QVERIFY(removed.contains("untouched"));
        QVERIFY(QFileInfo::exists(dir.filePath("kit/presentation.md")) &&
                !QFileInfo::exists(library + "/kit"));
        QCOMPARE(templates::remove("frozen", &removed), QString());
        QVERIFY(!QFileInfo::exists(library + "/frozen"));
        QVERIFY(templates::remove("nothing", &removed).contains("No template"));
    }
    void boldToneColorsBoldWords() {
        Deck deck;
        // Bold words in heading type, all one color, once made Qt merge fragments under the
        // formatter.
        deck.editSource(
            "---\ncolor_accent: \"#ff0000\"\ncolor_background: \"#000000\"\n---\n\n"
            "<Text font=\"heading\" size=\"120\" tone=\"white\">**Big** words</Text>\n\n---\n\n"
            "<Text font=\"heading\" size=\"120\" tone=\"white\" bold-tone=\"accent\">**Big** "
            "words</Text>\n\n---\n\n"
            "<Column bold-tone=\"#00ff00\">\n# Plain **Lit** plain\n</Column>\n");
        auto count = [](const QImage &image, const QColor &color, const QRect &area) {
            int n = 0;
            for (int y = area.top(); y < area.bottom(); y += 2)
                for (int x = area.left(); x < area.right(); x += 2)
                    n += nearColor(image.pixelColor(x, y), color, 40);
            return n;
        };
        const QImage white = renderSlide(deck, 0);
        QCOMPARE(count(white, QColor("#ff0000"), white.rect()),
                 0); // A tone colors bold words with it.
        const QImage red = renderSlide(deck, 1);
        QVERIFY(count(red, QColor("#ff0000"), red.rect()) > 200);
        QVERIFY(count(red, QColor("#ffffff"), red.rect()) > 200);
        // In a # heading only the bold word changes color, not the heading's own text before it.
        const QImage heading = renderSlide(deck, 2);
        const int green = count(heading, QColor("#00ff00"), heading.rect());
        QVERIFY2(green > 50, qPrintable(QString::number(green)));
        int left = 1920, right = 0;
        for (int y = 0; y < 1080; y += 2)
            for (int x = 0; x < 1920; x += 2)
                if (nearColor(heading.pixelColor(x, y), QColor("#00ff00"), 40))
                    left = qMin(left, x), right = qMax(right, x);
        int ink = 1920;
        for (int y = 0; y < 1080; y += 2)
            for (int x = 0; x < 1920; x += 2)
                if (heading.pixelColor(x, y).lightness() > 120 &&
                    !nearColor(heading.pixelColor(x, y), QColor("#00ff00"), 40))
                    ink = qMin(ink, x);
        QVERIFY2(ink < left,
                 qPrintable(QString("plain text from %1, green from %2").arg(ink).arg(left)));
    }
    void templateSectionsGroupSlides() {
        QTemporaryDir dir;
        // A section mark, a comment that documents a definition, and speaker notes.
        write(dir.filePath("kit.md"),
              "---\ncolor_accent: \"#123456\"\n---\n\n<!-- hype: section=\"Openers\" -->\n\n# "
              "Welcome\n\n---\n\n"
              "<!-- hype: section=\"Case study · Acme\" frame=\"none\" -->\n\n<!-- The cover of a "
              "case study. -->\n\n"
              "<Define name=\"Cover\" client=\"\">\n# {client}\n</Define>\n\n<Cover "
              "client=\"Acme\"/>\n\n<!-- Say the numbers slowly. -->\n\n"
              "---\n\n# Acme results\n\n---\n\n<!-- hype: section=\"\" -->\n\n<!-- Only "
              "definitions here. -->\n\n"
              "<Define name=\"Unused\">\nx\n</Define>\n\n---\n\n# Loose\n");
        const auto starters = templates::starterSlides(dir.filePath("kit.md"));
        QCOMPARE(starters.size(), 4);
        QCOMPARE(starters[0].section, QString("Openers"));
        QCOMPARE(starters[1].section, QString("Case study · Acme"));
        QCOMPARE(starters[2].section, QString("Case study · Acme"));
        QCOMPARE(starters[3].section, QString()); // An empty mark ends the section.
        QCOMPARE(starters[1].label, QString("Cover · Acme"));
        // A copy keeps the slide's own properties and notes, not the section or the definition's
        // documentation.
        QVERIFY(starters[1].source.contains("<!-- hype: frame=\"none\" -->"));
        QVERIFY(!starters[1].source.contains("section="));
        QVERIFY(!starters[1].source.contains("The cover of a case study"));
        QVERIFY(starters[1].source.contains("Say the numbers slowly"));
        QVERIFY(!starters[0].source.contains("<!--"));
        QCOMPARE(
            templates::withoutTemplateMarks("<!-- hype: frame=\"none\" section=\"A\" -->\n# X\n"),
            QString("<!-- hype: frame=\"none\" -->\n# X\n"));

        // A section's slides arrive together, in order, after the selection.
        write(dir.filePath("talk.md"), "---\ntemplate: kit.md\n---\n\n# One\n\n---\n\n# Two\n");
        Deck deck;
        QVERIFY(deck.loadPath(dir.filePath("talk.md"), false));
        const QVariantList slides = deck.templateSlides();
        QCOMPARE(slides.size(), 4);
        QCOMPARE(slides[2].toMap()["section"].toString(), QString("Case study · Acme"));
        deck.select(0);
        deck.addTemplateSlides({1, 2});
        QCOMPARE(deck.count(), 4);
        QCOMPARE(deck.selected(), 1);
        QVERIFY(deck.slide(1).contains("<Cover client=\"Acme\"/>"));
        QVERIFY(deck.slide(2).contains("# Acme results"));
        QVERIFY(deck.slide(3).contains("# Two"));
        QCOMPARE(slideProblems(deck.slide(1), deck.baseDir(), deck.slidePalette(1)), QStringList());
        // Indices out of range add nothing.
        deck.addTemplateSlides({9});
        QCOMPARE(deck.count(), 4);
    }
    void desktopThemeIsFollowed() {
        QTemporaryDir dir;
        const bool had = qEnvironmentVariableIsSet("XDG_STATE_HOME");
        const QByteArray old = qgetenv("XDG_STATE_HOME");
        qputenv("XDG_STATE_HOME", dir.filePath("state").toUtf8());
        const auto restore = qScopeGuard(
            [&] { had ? qputenv("XDG_STATE_HOME", old) : qunsetenv("XDG_STATE_HOME"); });
        const QString current = dir.filePath("state/omarchy/current");
        QVERIFY(QDir().mkpath(dir.filePath("themes/dusk")) &&
                QDir().mkpath(dir.filePath("themes/dawn")) && QDir().mkpath(current));
        write(dir.filePath("themes/dusk/colors.toml"),
              "background = \"#102030\"\nforeground = \"#eeeeee\"\naccent = \"#ff0000\"\n");
        write(dir.filePath("themes/dawn/colors.toml"),
              "background = \"#f0e0d0\"\nforeground = \"#111111\"\naccent = \"#0000ff\"\n");
        QVERIFY(QFile::link(dir.filePath("themes/dusk"), current + "/theme"));
        write(dir.filePath("talk.md"), "# Hello\n");
        Deck deck;
        QVERIFY(deck.themeNames().contains("current"));
        QCOMPARE(deck.themeChoices().first().toMap()["label"].toString(), QString("Desktop theme"));
        QVERIFY(deck.loadPath(dir.filePath("talk.md"), false));
        deck.chooseTheme("current");
        QVERIFY(deck.source().contains("theme: \"current\"") && !deck.source().contains("color_"));
        QVERIFY2(deck.savePath(dir.filePath("talk.md")), qPrintable(deck.status()));
        QCOMPARE(deck.palette()["background"].toString(), QString("#102030"));
        // Omarchy switches themes by replacing the link; the open presentation repaints.
        QSignalSpy changed(&deck, &Deck::changed);
        QTest::qWait(300);
        QVERIFY(QFile::remove(current + "/theme"));
        QVERIFY(QFile::link(dir.filePath("themes/dawn"), current + "/theme"));
        QTRY_VERIFY(changed.size() > 0);
        QCOMPARE(deck.palette()["background"].toString(), QString("#f0e0d0"));
        // The built-in Omarchy template follows the desktop too.
        Deck omarchy;
        omarchy.editSource("---\ntemplate: omarchy\n---\n\n# Hi\n");
        QCOMPARE(omarchy.palette()["background"].toString(), QString("#f0e0d0"));
        QCOMPARE(omarchy.palette()["template_error"].toString(), QString());
        QCOMPARE(omarchy.templateSlides().size(), 7);
        // A theme the presentation chooses recolors its template, the desktop's included.
        write(dir.filePath("brand.md"),
              "---\ncolor_background: \"#ffffff\"\ncolor_brand: \"#00ff00\"\n---\n");
        Deck branded;
        branded.editSource("---\ntemplate: \"" + dir.filePath("brand.md") + "\"\n---\n\n# Hi\n");
        QCOMPARE(branded.palette()["background"].toString(), QString("#ffffff"));
        branded.chooseTheme("current");
        QCOMPARE(branded.palette()["background"].toString(), QString("#f0e0d0"));
        QCOMPARE(branded.palette()["brand"].toString(), QString("#00ff00"));
    }
    void fontsRequestedInheritedAndChosen() {
        // The families a presentation names: front matter and props, not the names that point at
        // them.
        const QStringList families =
            fonts::requested({"font: \"Encode Sans\"\nfont_heading: \"Poppins\"\nfont_display: "
                              "Oswald\ntheme: paper\n",
                              "font: \"Overridden Body\"\nfont_heading: \"Overridden Heading\"\n"
                              "font_code: \"Inherited Code\"\n"},
                             {"<Text font=\"display\">x</Text>\n<Card font='Playfair "
                              "Display'/>\n<Text font=\"heading\">y</Text>\n"
                              "<Text font=\"sans-serif\">z</Text>\n<Define name=\"X\">\n<Text "
                              "font=\"{face}\">t</Text>\n</Define>"});
        QCOMPARE(families,
                 QStringList({"Encode Sans", "Poppins", "Oswald", "Inherited Code", "Playfair Display"}));
        QVERIFY(fonts::available("sans-serif"));
        QVERIFY(!fonts::available("No Such Family 12345"));
        QVERIFY(fonts::available(QFontDatabase::families().value(0)));

        // A component's font reaches the text inside it, and font_<name> aliases resolve.
        QTemporaryDir dir;
        const QString mono =
            QFontDatabase::families(QFontDatabase::Any).filter("Liberation Mono").value(0);
        if (mono.isEmpty())
            QSKIP("Liberation Mono is not installed");
        auto inkWidth = [&](const QString &markdown) {
            Deck deck;
            deck.editSource("---\nfont: \"Liberation Sans\"\nfont_code: \"Liberation Mono\"\n"
                            "color_background: \"#ffffff\"\ncolor_foreground: "
                            "\"#000000\"\ncolor_accent: \"#000000\"\n---\n\n" +
                            markdown);
            QImage image(1920, 1080, QImage::Format_ARGB32_Premultiplied);
            image.fill(Qt::transparent);
            QPainter painter(&image);
            paintSlide(&painter, image.rect(), deck.slide(0), dir.path(), deck.slidePalette(0));
            painter.end();
            QRect ink;
            for (int y = 0; y < 1080; ++y)
                for (int x = 0; x < 1920; ++x)
                    if (image.pixelColor(x, y).lightness() < 128)
                        ink |= QRect(x, y, 1, 1);
            return ink.width();
        };
        const QString text = "<Text size=\"40\">iiiiiiiiii</Text>\n";
        const int plain = inkWidth("<Column>\n" + text + "</Column>\n");
        const int inherited = inkWidth("<Column font=\"code\">\n" + text + "</Column>\n");
        QVERIFY2(inherited > plain * 2, qPrintable(QString("%1 vs %2").arg(inherited).arg(plain)));
        // A component's own heading choice gives way to a font set on the component.
        QVERIFY(inkWidth("<Stat value=\"iiiiii\" font=\"code\"/>\n") >
                inkWidth("<Stat value=\"iiiiii\"/>\n") * 2);
    }
    void googleFontsInTheEditor() {
        if (!qEnvironmentVariableIsSet("HYPE_GUI_TESTS"))
            QSKIP("Set HYPE_GUI_TESTS=1 with local multimedia access");
        QTemporaryDir cache;
        QVERIFY(QDir(cache.path()).mkpath("hype"));
        write(cache.filePath("hype/google-fonts.json"),
              "[{\"name\":\"Poppins\",\"category\":\"Sans Serif\",\"styles\":[\"400\",\"900\"]},"
              "{\"name\":\"Playfair Display\",\"category\":\"Serif\",\"styles\":[\"400\"]}]");
        const QByteArray oldCache = qgetenv("XDG_CACHE_HOME");
        qputenv("XDG_CACHE_HOME", cache.path().toUtf8());
        qputenv("HYPE_FONT_DOWNLOADS", "0");
        const auto restore = qScopeGuard([&] {
            qputenv("XDG_CACHE_HOME", oldCache);
            qunsetenv("HYPE_FONT_DOWNLOADS");
        });
        QTemporaryDir files;
        write(files.path() + "/talk.md", "# Fonts\n");
        Deck deck;
        QQuickStyle::setStyle("Basic");
        qmlRegisterType<SlideItem>("Hype", 1, 0, "SlideCanvas");
        qmlRegisterType<AppTheme>("Hype", 1, 0, "AppTheme");
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("deck", &deck);
        engine.addImageProvider("slides", new Thumbnails(&deck));
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto window = qobject_cast<QQuickWindow *>(engine.rootObjects()[0]);
        QVERIFY(deck.loadPath(files.path() + "/talk.md"));
        auto picker = window->findChild<QQuickItem *>("fontPicker");
        QVERIFY(picker);
        const QStringList model = picker->property("model").toStringList();
        QCOMPARE(model.last(), QString("Google Fonts…"));
        QVERIFY(QMetaObject::invokeMethod(picker, "activated", Q_ARG(int, model.size() - 1)));
        auto dialog = window->findChild<QObject *>("googleFontsDialog");
        QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("visible").toBool());
        auto query = window->findChild<QQuickItem *>("googleFontsQuery");
        QVERIFY(query);
        query->setProperty("text", "play");
        QTRY_COMPARE(dialog->property("results").toStringList(), QStringList({"Playfair Display"}));
        QVERIFY(QMetaObject::invokeMethod(query, "accepted"));
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(deck.fontName(), QString("Playfair Display"));
        QVERIFY(deck.source().contains("font: \"Playfair Display\""));
    }
    void lookPickerAndTemplateSlidesInTheEditor() {
        if (!qEnvironmentVariableIsSet("HYPE_GUI_TESTS"))
            QSKIP("Set HYPE_GUI_TESTS=1");
        QTemporaryDir dir;
        const bool had = qEnvironmentVariableIsSet("XDG_DATA_HOME");
        const QByteArray old = qgetenv("XDG_DATA_HOME");
        qputenv("XDG_DATA_HOME", dir.filePath("data").toUtf8());
        const auto restore =
            qScopeGuard([&] { had ? qputenv("XDG_DATA_HOME", old) : qunsetenv("XDG_DATA_HOME"); });
        QVERIFY(QDir(dir.path()).mkpath("templates/brand"));
        write(dir.filePath("templates/brand/presentation.md"),
              "---\ncolor_accent: \"#123456\"\n---\n\n<Define name=\"Big\">\n# "
              "{children}\n</Define>\n\n<Big>Opening</Big>\n\n---\n\n# Agenda\n\n- One\n");
        write(dir.filePath("talk.md"), "---\ntitle: Talk\ntheme: tokyo-night\ncolor_background: "
                                       "\"#000000\"\n---\n\n# Hello\n");
        Deck deck;
        QQuickStyle::setStyle("Basic");
        qmlRegisterType<SlideItem>("Hype", 1, 0, "SlideCanvas");
        qmlRegisterType<AppTheme>("Hype", 1, 0, "AppTheme");
        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlApplicationEngine::warnings, this, [&](const QList<QQmlError> &list) {
            for (const auto &error : list)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("deck", &deck);
        engine.addImageProvider("slides", new Thumbnails(&deck));
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto window = qobject_cast<QQuickWindow *>(engine.rootObjects()[0]);
        QVERIFY(deck.loadPath(dir.filePath("talk.md"), false));
        // The look picker lists the folder's template beside the ones Hype has, and themes.
        auto picker = window->findChild<QObject *>("lookPicker");
        QVERIFY(picker);
        QVERIFY(QMetaObject::invokeMethod(picker, "open"));
        QTRY_VERIFY(picker->property("visible").toBool());
        QVERIFY(window->property("popupOpen").toBool());
        QStringList names;
        for (const QVariant &entry : picker->property("templateList").toList())
            names << entry.toMap()["name"].toString();
        QCOMPARE(names, QStringList({"brand", "omarchy"}));
        // Each template is a card with its preview, drawn in the popup's layer.
        std::function<QQuickItem *(QQuickItem *, const QString &)> visual =
            [&](QQuickItem *item, const QString &name) -> QQuickItem * {
            if (item->objectName() == name)
                return item;
            for (QQuickItem *child : item->childItems())
                if (QQuickItem *found = visual(child, name))
                    return found;
            return nullptr;
        };
        QTRY_VERIFY(visual(window->contentItem()->parentItem() ? window->contentItem()->parentItem()
                                                               : window->contentItem(),
                           "template:brand"));
        QVERIFY(!picker->property("themeList").toList().isEmpty());
        QVERIFY(QMetaObject::invokeMethod(picker, "chooseTemplate", Q_ARG(QVariant, "brand")));
        QTRY_VERIFY(!picker->property("visible").toBool());
        QCOMPARE(deck.templateName(), QString("brand"));
        QCOMPARE(deck.palette()["accent"].toString(), QString("#123456"));
        // Ctrl+Shift+Enter offers the template's slides; choosing one adds it after this slide.
        auto starters = window->findChild<QObject *>("templateSlidesDialog");
        QVERIFY(starters);
        window->requestActivate();
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(starters->property("visible").toBool());
        QCOMPARE(starters->property("slides").toList().size(), 2);
        // Typing narrows the slides; Enter adds the highlighted one.
        auto search = window->findChild<QQuickItem *>("templateSlideSearch");
        QVERIFY(search);
        QTRY_VERIFY(search->hasActiveFocus());
        for (const char key : QByteArray("agen"))
            QTest::keyClick(window, key);
        QTRY_COMPARE(starters->property("matches").toList().size(), 1);
        QCOMPARE(starters->property("current").toInt(), 1);
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!starters->property("visible").toBool());
        QCOMPARE(deck.count(), 2);
        QVERIFY(deck.slideText().startsWith("# Agenda"));
        // Save as template: a name, then a link in the library.
        auto saveDialog = window->findChild<QObject *>("saveTemplateDialog");
        QVERIFY(saveDialog);
        QVERIFY(QMetaObject::invokeMethod(saveDialog, "open"));
        QTRY_VERIFY(saveDialog->property("visible").toBool());
        auto field = window->findChild<QQuickItem *>("templateNameField");
        QCOMPARE(field->property("text").toString(), QString("talk"));
        QVERIFY(QMetaObject::invokeMethod(saveDialog, "save"));
        QTRY_VERIFY(!saveDialog->property("visible").toBool());
        QVERIFY(QFileInfo(dir.filePath("data/hype/templates/talk/presentation.md")).isSymLink());
        QVERIFY(!deck.dirty());
        // Saving again under the same name asks to replace it.
        QVERIFY(QMetaObject::invokeMethod(saveDialog, "open"));
        QTRY_VERIFY(saveDialog->property("visible").toBool());
        QVERIFY(QMetaObject::invokeMethod(saveDialog, "save"));
        QVERIFY(saveDialog->property("replacing").toBool());
        QCOMPARE(window->findChild<QObject *>("saveTemplateButton")->property("text").toString(),
                 QString("Replace"));
        QVERIFY(QMetaObject::invokeMethod(saveDialog, "save"));
        QTRY_VERIFY(!saveDialog->property("visible").toBool());
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join("\n")));
        window->setProperty("allowClose", true);
        window->close();
    }
    void wordCloudKeepsLabelsEditableAndApart() {
        Deck deck;
        deck.chooseFont("sans-serif");
        const QString source = "<!-- hype: layout=\"cloud\" -->\n# Ideas\n"
                               "## A bigger idea\n### Small computers\n### Creative tools\n"
                               "#### Better defaults\n#### Local services\n##### Themes\n"
                               "##### Touch controls\n###### Experiments\n> A preview\n"
                               "<!-- hidden speaker notes -->";
        deck.editSlide(source);
        const auto media = parseMedia(deck.slideSource(), deck.baseDir());
        QCOMPARE(media.layout, QString("cloud"));
        QCOMPARE(media.heading, QString("# Ideas"));
        QVERIFY(slideProblems(source, deck.baseDir()).isEmpty());
        const QRectF area(120, 210, 1680, 720);
        const auto cloud = layoutWordCloud(media.text, deck.palette(), area);
        QVERIFY2(cloud.error.isEmpty(), qPrintable(cloud.error));
        QCOMPARE(cloud.labels.size(), 8);
        QCOMPARE(cloud.footer, QString("A preview"));
        QVERIFY(cloud.labels.first().font.pixelSize() > cloud.labels.last().font.pixelSize());
        QVERIFY(cloud.labels.first().font.weight() > cloud.labels.last().font.weight());
        const auto repeat = layoutWordCloud(media.text, deck.palette(), area);
        for (int i = 0; i < cloud.labels.size(); ++i) {
            QVERIFY(area.contains(cloud.labels[i].rect));
            QCOMPARE(cloud.labels[i].rect, repeat.labels[i].rect);
            for (int j = i + 1; j < cloud.labels.size(); ++j)
                QVERIFY(!cloud.labels[i].rect.intersects(cloud.labels[j].rect));
        }
        Thumbnails provider(&deck);
        const auto before = provider.requestImage(deck.renderId(0), nullptr, QSize(1920, 1080));
        QString edited = source;
        edited.replace("Creative tools", "Personal tools");
        deck.editSlide(edited);
        const auto after = provider.requestImage(deck.renderId(0), nullptr, QSize(1920, 1080));
        QVERIFY(before != after);
        QCOMPARE(before.copy(0, 0, 1920, 190), after.copy(0, 0, 1920, 190));
        QVERIFY(deck.slideSource().contains("### Personal tools"));
        QVERIFY(deck.slideSource().contains("hidden speaker notes"));
    }
    void wordCloudRejectsUnsupportedContent() {
        const QString directive = "<!-- hype: layout=\"cloud\" -->\n";
        QVERIFY(!slideProblems(directive + "## No title", ".").isEmpty());
        QVERIFY(!slideProblems(directive + "# Title", ".").isEmpty());
        QVERIFY(!slideProblems(directive + "# Title\n- A list", ".").isEmpty());
        QVERIFY(!slideProblems(directive + "# Title\n## Label\n![](image.png)", ".").isEmpty());
        const auto literal = parseMedia("```html\n" + directive + "```\n# Title", ".");
        QVERIFY(literal.layout.isEmpty());
        Deck deck;
        const auto tooWide =
            layoutWordCloud("## " + QString(2000, 'M'), deck.palette(), QRectF(0, 0, 200, 100));
        QVERIFY(!tooWide.error.isEmpty());
    }
    void captionTableKeepsNamesUnderPortraits() {
        QTemporaryDir tmp;
        QVERIFY(QDir().mkpath(tmp.path() + "/images"));
        QImage picture(1660, 530, QImage::Format_RGB32);
        picture.fill(Qt::blue);
        QVERIFY(picture.save(tmp.path() + "/images/portraits.png"));
        Deck deck;
        QVERIFY(deck.savePath(tmp.path() + "/talk.md"));
        const QString source = "![layout=caption](portraits.png)";
        const QString names =
            "| **Krzysztof Wilczyński** | **outfoxxed** | **Emir Beganović** |\n"
            "| :---: | :---: | :---: |\n"
            "| Head of Omarchy Kernel | Head of Omarchy Shell | Head of Infrastructure |";
        deck.editSlide(source);
        Thumbnails provider(&deck);
        const auto empty = provider.requestImage(deck.renderId(0), nullptr, QSize(1920, 1080));
        deck.editSlide(source + "\n\n" + names);
        const auto media = parseMedia(deck.slideSource(), deck.baseDir());
        QVERIFY(media.error.isEmpty());
        QVERIFY(!media.span);
        QCOMPARE(media.overlay, 0.0);
        const auto captioned = provider.requestImage(deck.renderId(0), nullptr, QSize(1920, 1080));
        QCOMPARE(captioned.copy(0, 0, 1920, 650), empty.copy(0, 0, 1920, 650));
        QVERIFY(captioned.copy(130, 650, 1660, 260) != empty.copy(130, 650, 1660, 260));
        QTextDocument doc;
        layoutSlideText(doc, names, deck.palette(), 48, 1660, true, false, true);
        QTextTable *table = nullptr;
        for (auto it = doc.rootFrame()->begin(); !it.atEnd(); ++it)
            if (auto found = qobject_cast<QTextTable *>(it.currentFrame()))
                table = found;
        QVERIFY(table);
        QCOMPARE(table->columns(), 3);
        const auto widths = table->format().columnWidthConstraints();
        QCOMPARE(widths.size(), 3);
        for (const auto &width : widths) {
            QCOMPARE(width.type(), QTextLength::PercentageLength);
            QVERIFY(qAbs(width.rawValue() - 100.0 / 3) < 0.001);
        }
        const auto video = parseMedia("![layout=caption](demo.mp4)\n\n" + names, tmp.path());
        QCOMPARE(mediaRect(video), mediaRect(media));
        deck.setMediaMode("overlay");
        deck.setMediaMode("caption");
        QCOMPARE(parseMedia(deck.slideSource(), deck.baseDir()).layout, QString("caption"));
        QVERIFY(deck.slideSource().contains("Krzysztof Wilczyński"));
    }
    void captionRightKeepsMediaSharpAndCaptionBelow() {
        QTemporaryDir tmp;
        QVERIFY(QDir().mkpath(tmp.path() + "/images"));
        QImage picture(1780, 800, QImage::Format_RGB32);
        picture.fill(Qt::black);
        QPainter painter(&picture);
        painter.fillRect(QRect(890, 0, 890, 800), Qt::white);
        painter.end();
        QVERIFY(picture.save(tmp.path() + "/images/collage.png"));
        Deck deck;
        QVERIFY(deck.savePath(tmp.path() + "/talk.md"));
        const QString source = "![layout=caption-right](collage.png)";
        deck.editSlide(source);
        Thumbnails provider(&deck);
        const auto empty = provider.requestImage(deck.renderId(0), nullptr, QSize(1920, 1080));
        deck.editSlide(source + "\n\nand **800+ community patrons**");
        const auto media = parseMedia(deck.slideSource(), deck.baseDir());
        QVERIFY(media.error.isEmpty());
        QVERIFY(!media.span);
        QCOMPARE(media.overlay, 0.0);
        const auto captioned = provider.requestImage(deck.renderId(0), nullptr, QSize(1920, 1080));
        QCOMPARE(captioned.copy(0, 0, 1920, 870), empty.copy(0, 0, 1920, 870));
        QCOMPARE(captioned.copy(0, 870, 1030, 210), empty.copy(0, 870, 1030, 210));
        QVERIFY(captioned.copy(1030, 870, 790, 160) != empty.copy(1030, 870, 790, 160));
        QCOMPARE(captioned.pixelColor(959, 400), QColor(Qt::black));
        QCOMPARE(captioned.pixelColor(960, 400), QColor(Qt::white));
        QCOMPARE(captioned.pixelColor(10, 10), QColor(deck.palette()["background"].toString()));
        deck.editSlide(source + "\n\nand **900+ community patrons**");
        const auto changed = provider.requestImage(deck.renderId(0), nullptr, QSize(1920, 1080));
        QVERIFY(changed != captioned);
        QCOMPARE(changed.copy(0, 0, 1920, 870), captioned.copy(0, 0, 1920, 870));
        deck.editSlide(
            "![layout=caption-right overlay=0.5](collage.png)\n\nand **900+ community patrons**");
        const auto dimmed = provider.requestImage(deck.renderId(0), nullptr, QSize(1920, 1080));
        QVERIFY(dimmed.pixelColor(1200, 400).red() < changed.pixelColor(1200, 400).red());
        QCOMPARE(dimmed.copy(0, 870, 1920, 210), changed.copy(0, 870, 1920, 210));
        const auto video = parseMedia("![layout=caption-right](demo.mp4)\n\nCaption", tmp.path());
        QCOMPARE(mediaRect(video), mediaRect(media));
        deck.setMediaMode("overlay");
        deck.setMediaMode("caption-right");
        QCOMPARE(parseMedia(deck.slideSource(), deck.baseDir()).layout, QString("caption-right"));
        QVERIFY(deck.slideSource().contains("900+ community patrons"));
        deck.editSlide(source + "\n\n# Backed By\n\nand **800+ community patrons**");
        const auto titledMedia = parseMedia(deck.slideSource(), deck.baseDir());
        QCOMPARE(titledMedia.heading, QString("# Backed By"));
        QVERIFY(!titledMedia.text.contains("Backed By"));
        const auto titled = provider.requestImage(deck.renderId(0), nullptr, QSize(1920, 1080));
        // The title gets its own space while the editable caption stays fixed.
        QCOMPARE(titled.copy(0, 870, 1920, 210), captioned.copy(0, 870, 1920, 210));
        QVERIFY(titled.copy(0, 0, 1920, 170) != empty.copy(0, 0, 1920, 170));
        deck.editSlide(source + "\n\n# Our Backers\n\nand **800+ community patrons**");
        const auto renamed = provider.requestImage(deck.renderId(0), nullptr, QSize(1920, 1080));
        QCOMPARE(renamed.copy(0, 180, 1920, 900), titled.copy(0, 180, 1920, 900));
        QVERIFY(renamed.copy(0, 0, 1920, 170) != titled.copy(0, 0, 1920, 170));
    }
    void pasteNamedMedia() {
        QTemporaryDir tmp;
        Deck d;
        d.editSource("# One\n\n---\n\n# Two\n");
        QVERIFY(d.savePath(tmp.path() + "/talk.md"));
        d.select(1);
        const QString before = d.source(), first = d.slide(0);
        QImage image(20, 12, QImage::Format_RGB32);
        image.fill(Qt::red);
        QApplication::clipboard()->setImage(image);
        QSignalSpy request(&d, &Deck::pasteRequested);
        QVERIFY(d.pasteMedia());
        QTRY_VERIFY_WITH_TIMEOUT(!d.compressingImage(), 10000);
        QCOMPARE(request.size(), 1);
        d.cancelPaste();
        QCOMPARE(d.source(), before);
        QVERIFY(!QDir(tmp.path() + "/images").exists());
        QVERIFY(d.pasteMedia());
        QTRY_VERIFY_WITH_TIMEOUT(!d.compressingImage(), 10000);
        QVERIFY(d.savePastedMedia("City at night.png").isEmpty());
        QCOMPARE(QImage(tmp.path() + "/images/City at night.png"), image);
        QCOMPARE(d.slide(0), first);
        QCOMPARE(d.selected(), 1);
        QVERIFY(d.slideSource().contains("# Two"));
        QCOMPARE(parseMedia(d.slideSource(), tmp.path()).file, "City at night.png");
        d.undo();
        QCOMPARE(d.source(), before);

        write(tmp.path() + "/original.webm", "video file bytes");
        auto files = new QMimeData;
        files->setUrls({QUrl::fromLocalFile(tmp.path() + "/original.webm")});
        files->setImageData(image); // File-manager thumbnails must not replace the video.
        QApplication::clipboard()->setMimeData(files);
        QVERIFY(d.pasteMedia());
        QTRY_VERIFY_WITH_TIMEOUT(!d.compressingImage(), 10000);
        QVERIFY(d.savePastedMedia("Demo").isEmpty());
        QFile video(tmp.path() + "/videos/Demo.webm");
        QVERIFY(video.open(QIODevice::ReadOnly));
        QCOMPARE(video.readAll(), QByteArray("video file bytes"));
        QVERIFY(parseMedia(d.slideSource(), tmp.path()).video);
        auto raw = new QMimeData;
        raw->setData("video/mp4", "raw video bytes");
        QApplication::clipboard()->setMimeData(raw);
        QVERIFY(d.pasteMedia());
        QTRY_VERIFY_WITH_TIMEOUT(!d.compressingImage(), 10000);
        QVERIFY(d.savePastedMedia("Second demo").isEmpty());
        QFile rawVideo(tmp.path() + "/videos/Second demo.mp4");
        QVERIFY(rawVideo.open(QIODevice::ReadOnly));
        QCOMPARE(rawVideo.readAll(), QByteArray("raw video bytes"));
        QVERIFY(!d.slideSource().contains("Demo.webm"));
        QCOMPARE(parseMedia(d.slideSource(), tmp.path()).file, "Second demo.mp4");
        QApplication::clipboard()->setText("ordinary text");
        QVERIFY(!d.pasteMedia());
    }
    void pastedImagesUse4kBudget() {
        QTemporaryDir tmp;
        Deck deck;
        QVERIFY(deck.savePath(tmp.path() + "/talk.md"));
        QImage original(4800, 3600, QImage::Format_ARGB32);
        original.fill(QColor(30, 80, 150, 128));
        for (bool span : {false, true}) {
            deck.editSource(span ? "# Background image\n" : "");
            QApplication::clipboard()->setImage(original);
            QVERIFY(deck.pasteMedia());
            QTRY_VERIFY_WITH_TIMEOUT(!deck.compressingImage(), 10000);
            QVERIFY(deck.savePastedMedia(span ? "span" : "fit").isEmpty());
            const auto media = parseMedia(deck.slideSource(), tmp.path());
            const QImage saved(media.path);
            QCOMPARE(saved.size(), span ? QSize(3840, 2880) : QSize(2880, 2160));
            const QColor pixel = saved.pixelColor(100, 100);
            QCOMPARE(pixel.alpha(), 128);
            QVERIFY(qAbs(pixel.red() - 30) <= 1 && qAbs(pixel.green() - 80) <= 1 &&
                    qAbs(pixel.blue() - 150) <= 1); // Premultiplied resampling rounds channels.
            QVERIFY(QFileInfo(media.path).size() < 100000);
        }
        // Copied still files follow the same sizing, without altering the source.
        const QString source = tmp.path() + "/original.png";
        QVERIFY(original.save(source));
        const qint64 originalBytes = QFileInfo(source).size();
        auto files = new QMimeData;
        files->setUrls({QUrl::fromLocalFile(source)});
        QApplication::clipboard()->setMimeData(files);
        deck.editSource("");
        QVERIFY(deck.pasteMedia());
        QTRY_VERIFY_WITH_TIMEOUT(!deck.compressingImage(), 10000);
        QVERIFY(deck.savePastedMedia("copied").isEmpty());
        QCOMPARE(QImage(parseMedia(deck.slideSource(), tmp.path()).path).size(), QSize(2880, 2160));
        QCOMPARE(QFileInfo(source).size(), originalBytes);
        QCOMPARE(QImage(source).size(), original.size());
        // Never flatten animation while optimizing a copied image.
        const QString animation = QFINDTESTDATA("fixtures/animated.webp");
        files = new QMimeData;
        files->setUrls({QUrl::fromLocalFile(animation)});
        QApplication::clipboard()->setMimeData(files);
        QVERIFY(deck.pasteMedia());
        QTRY_VERIFY_WITH_TIMEOUT(!deck.compressingImage(), 10000);
        QVERIFY(deck.savePastedMedia("animated").isEmpty());
        QFile before(animation), after(tmp.path() + "/images/animated.webp");
        QVERIFY(before.open(QIODevice::ReadOnly));
        QVERIFY(after.open(QIODevice::ReadOnly));
        QCOMPARE(after.readAll(), before.readAll());
        QCOMPARE(imageSizeForCanvas(QSize(100, 200), QSize(3840, 2160), true), QSize(100, 200));
    }
    void losslessImageCompression() {
        // Correlated noisy channels benefit from WebP's lossless channel transform.
        QImage original(640, 480, QImage::Format_RGB32);
        quint32 noise = 1;
        for (int y = 0; y < original.height(); ++y)
            for (int x = 0; x < original.width(); ++x) {
                noise = noise * 1664525 + 1013904223;
                original.setPixel(x, y, qRgb(noise >> 24, (noise >> 16) & 255, noise >> 24));
            }
        QString extension;
        const QByteArray encoded = compressedImage(original, &extension);
        QVERIFY(!encoded.isEmpty());
        QCOMPARE(QImage::fromData(encoded).convertToFormat(QImage::Format_RGB32), original);
        QCOMPARE(extension, QString("webp"));
        QVERIFY(encoded.size() < original.sizeInBytes() * 3 / 4);
    }
    void softeningMatchesStraightforwardBoxBlur() {
        // Three clamped horizontal/vertical box passes over premultiplied pixels,
        // written the obvious way. The renderer's faster blur must match it exactly.
        auto reference = [](QImage image, int radius) {
            const int diameter = radius * 2 + 1;
            for (int pass = 0; pass < 6; ++pass) {
                const bool horizontal = pass % 2 == 0;
                QImage output(image.size(), image.format());
                for (int y = 0; y < image.height(); ++y)
                    for (int x = 0; x < image.width(); ++x) {
                        int sum[4] = {};
                        for (int i = -radius; i <= radius; ++i) {
                            const QRgb color = image.pixel(horizontal ? qBound(0, x + i, image.width() - 1) : x,
                                                           horizontal ? y : qBound(0, y + i, image.height() - 1));
                            sum[0] += qRed(color); sum[1] += qGreen(color);
                            sum[2] += qBlue(color); sum[3] += qAlpha(color);
                        }
                        output.setPixel(x, y, qRgba(sum[0] / diameter, sum[1] / diameter,
                                                    sum[2] / diameter, sum[3] / diameter));
                    }
                image = output;
            }
            return image;
        };
        quint32 noise = 7;
        for (QSize size : {QSize(61, 37), QSize(5, 3)}) {
            QImage image(size, QImage::Format_ARGB32);
            for (int y = 0; y < size.height(); ++y)
                for (int x = 0; x < size.width(); ++x) {
                    noise = noise * 1664525 + 1013904223;
                    image.setPixel(x, y, qRgba(noise >> 24, (noise >> 16) & 255, (noise >> 8) & 255,
                                               x % 7 ? noise & 255 : 0));
                }
            image = image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
            // Softening scales a two-pixel radius at 1080p with the picture: 3 and 4 pixels here.
            QCOMPARE(softenedImage(image, QSizeF(size.width() * 2 / 3.0, 1)), reference(image, 3));
            QCOMPARE(softenedImage(image, QSizeF(size.width() / 2.0, 1)), reference(image, 4));
        }
    }
    void pastedSlidesKeepBalancedSpacing() {
        QTemporaryDir tmp;
        Deck d;
        d.editSource("# Start\n");
        QVERIFY(d.savePath(tmp.path() + "/talk.md"));
        QImage image(10, 10, QImage::Format_RGB32);
        image.fill(Qt::red);
        QApplication::clipboard()->setImage(image);
        d.addSlide();
        QVERIFY(d.pasteMedia());
        QTRY_VERIFY_WITH_TIMEOUT(!d.compressingImage(), 10000);
        QVERIFY(d.savePastedMedia("first").isEmpty());
        d.addSlide();
        QVERIFY(d.pasteMedia());
        QTRY_VERIFY_WITH_TIMEOUT(!d.compressingImage(), 10000);
        QVERIFY(d.savePastedMedia("second").isEmpty());
        d.addSlide();
        d.editSlide("# End");
        const QString expected = "# Start\n\n---\n\n![](<first.png>)\n\n---\n\n"
                                 "![](<second.png>)\n\n---\n\n# End\n";
        QCOMPARE(d.source(), expected);
        d.moveSlide(1, 2);
        QCOMPARE(d.source(), "# Start\n\n---\n\n![](<second.png>)\n\n---\n\n"
                             "![](<first.png>)\n\n---\n\n# End\n");
        d.undo();
        QCOMPARE(d.source(), expected);
        d.select(1);
        QCOMPARE(d.slideText(), "![](<first.png>)");
        d.addSlide();
        QCOMPARE(d.count(), 5);
        QCOMPARE(d.slideText(), QString());
        QVERIFY(d.source().contains("![](<first.png>)\n\n---\n\n---\n\n![](<second.png>)"));
    }
    void pasteValidatesNames() {
        QTemporaryDir tmp;
        Deck d;
        QVERIFY(d.savePath(tmp.path() + "/talk.md"));
        QVERIFY(QDir().mkpath(tmp.path() + "/images"));
        write(tmp.path() + "/images/existing.png", "keep existing");
        QImage image(10, 10, QImage::Format_RGB32);
        image.fill(Qt::blue);
        QApplication::clipboard()->setImage(image);
        QVERIFY(d.pasteMedia());
        QTRY_VERIFY_WITH_TIMEOUT(!d.compressingImage(), 10000);
        QVERIFY(d.savePastedMedia("../outside").contains("without folders"));
        QVERIFY(d.savePastedMedia("existing").contains("already exists"));
        QVERIFY(d.savePastedMedia("new name").isEmpty());
        QCOMPARE(QImage(tmp.path() + "/images/new name.png"), image);
        QVERIFY(!QFile::exists(tmp.path() + "/outside.png"));
        QFile existing(tmp.path() + "/images/existing.png");
        QVERIFY(existing.open(QIODevice::ReadOnly));
        QCOMPARE(existing.readAll(), QByteArray("keep existing"));
        QVERIFY(d.pasteMedia());
        QTRY_VERIFY_WITH_TIMEOUT(!d.compressingImage(), 10000);
        d.editSlide("# Changed while naming media");
        QVERIFY(d.savePastedMedia("wrong slide").contains("slide changed"));
        QVERIFY(!QFile::exists(tmp.path() + "/images/wrong slide.png"));
        d.cancelPaste();
    }
    void replaceSlideMedia() {
        const QString examples = "<!-- ![](comment.png) -->\n```md\n![](example.png)\n```\n"
                                 "Inline `![](inline.png)`\n# Title\n";
        const QString replacement = "![](<new.png>)";
        QCOMPARE(withMedia(examples + "![fit](old.png)\nCaption", replacement),
                 examples + replacement + "\nCaption");
        QCOMPARE(withMedia(examples, replacement), examples + "\n" + replacement + "\n");
    }
    void asynchronousExport() {
        const QString executable = QFINDTESTDATA("../build/hype");
        QVERIFY(!executable.isEmpty());
        QTemporaryDir tmp;
        Deck deck(nullptr, executable);
        QVERIFY(deck.savePath(tmp.path() + "/talk.md"));
        deck.editSource("# Unsaved snapshot\n---\n# Second\n---\n# Third\n");
        QSignalSpy finished(&deck, &Deck::exportFinished);
        int ticks = 0, updates = 0;
        QTimer heartbeat;
        connect(&heartbeat, &QTimer::timeout, [&] { ++ticks; });
        heartbeat.start(5);
        connect(&deck, &Deck::exportChanged, [&] { ++updates; });
        const QString pdfPath = tmp.path() + "/talk.pdf";
        deck.startExport("pdf", pdfPath);
        QVERIFY(deck.exporting());
        QCOMPARE(finished.size(), 0);
        // Further edits don't affect the in-flight snapshot.
        deck.editSource("# Edited while exporting\n");
        deck.startExport("pdf", tmp.path() + "/duplicate.pdf");
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 15000);
        QVERIFY(finished.last()[0].toBool());
        QVERIFY(!deck.exporting() && !deck.exportFailed());
        QVERIFY(ticks > 1 && updates > 2);
        QCOMPARE(deck.exportProgress(), 1.0);
        QVERIFY(!QFile::exists(tmp.path() + "/duplicate.pdf"));
        QPdfDocument pdf;
        QCOMPARE(pdf.load(pdfPath), QPdfDocument::Error::None);
        QCOMPARE(pdf.pageCount(), 3);
        QVERIFY(pdf.getAllText(0).text().contains("Unsaved snapshot"));
        QCOMPARE(deck.source(), QString("# Edited while exporting\n"));
        QVERIFY(deck.dirty());

        const QString pptxPath = tmp.path() + "/talk.pptx";
        deck.startExport("pptx", pptxPath);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 2, 15000);
        QVERIFY(finished.last()[0].toBool());
        QFile pptx(pptxPath);
        QVERIFY(pptx.open(QIODevice::ReadOnly));
        const QByteArray original = pptx.readAll();
        pptx.close();
        QVERIFY(original.startsWith("PK"));

        // Cancellation cannot damage an existing successful export.
        deck.startExport("pptx", pptxPath);
        deck.cancelExport();
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 3, 10000);
        QVERIFY(!finished.last()[0].toBool());
        QVERIFY(!deck.exporting() && !deck.exportFailed());
        QCOMPARE(deck.exportStatus(), QString("Export cancelled"));
        // Also cancel after the renderer has started reporting progress.
        deck.editSource("# One\n---\n# Two\n---\n# Three\n");
        auto cancelOnProgress = connect(&deck, &Deck::exportChanged, [&] {
            if (deck.exporting() && deck.exportProgress() > 0) deck.cancelExport();
        });
        deck.startExport("pptx", pptxPath);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 4, 10000);
        disconnect(cancelOnProgress);
        QVERIFY(!finished.last()[0].toBool());
        deck.editSource("![](missing.png)");
        deck.startExport("pptx", pptxPath);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 5, 10000);
        QVERIFY(!finished.last()[0].toBool());
        QVERIFY(deck.exportFailed());
        QVERIFY(deck.exportStatus().contains("missing.png"));
        QVERIFY(pptx.open(QIODevice::ReadOnly));
        QCOMPARE(pptx.readAll(), original);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCOMPARE(QDir(tmp.path()).entryList({".hype-export-*"}, QDir::Dirs | QDir::Hidden).size(), 0);

        Deck unavailable(nullptr, tmp.path() + "/missing-program");
        QSignalSpy failed(&unavailable, &Deck::exportFinished);
        unavailable.startExport("pdf", tmp.path() + "/failed.pdf");
        QTRY_COMPARE(failed.size(), 1);
        QVERIFY(!failed.last()[0].toBool());
        QVERIFY(!unavailable.exporting() && unavailable.exportFailed());
    }
    void pasteCompressionProgress() {
        if (qEnvironmentVariable("HYPE_GUI_TESTS") == "0")
            QSKIP("HYPE_GUI_TESTS=0 skips the window-level tests");
        QTemporaryDir files;
        Deck deck;
        QVERIFY(deck.savePath(files.path() + "/talk.md"));
        QQuickStyle::setStyle("Basic");
        qmlRegisterType<SlideItem>("Hype", 1, 0, "SlideCanvas");
        qmlRegisterType<AppTheme>("Hype", 1, 0, "AppTheme");
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("deck", &deck);
        engine.addImageProvider("slides", new Thumbnails(&deck));
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto window = qobject_cast<QQuickWindow *>(engine.rootObjects()[0]);
        auto progress = window->findChild<QObject *>("compressionDialog");
        auto naming = window->findChild<QObject *>("pasteDialog");
        QVERIFY(progress && naming);
        QImage image(20, 12, QImage::Format_RGB32);
        image.fill(Qt::red);
        QApplication::clipboard()->setImage(image);
        QSignalSpy requests(&deck, &Deck::pasteRequested);
        QSignalSpy shown(progress, SIGNAL(opened()));

        // Hold the worker queue to exercise the one-second delay deterministically,
        // without relying on machine speed or a deliberately enormous image.
        auto pool = QThreadPool::globalInstance();
        const int threads = pool->maxThreadCount();
        pool->setMaxThreadCount(1);
        auto restore = qScopeGuard([&] { pool->setMaxThreadCount(threads); });
        for (bool cancel : {false, true}) {
            QSemaphore entered, release;
            auto blocker = QtConcurrent::run([&] { entered.release(); release.acquire(); });
            entered.acquire();
            auto unblock = qScopeGuard([&] { release.release(); blocker.waitForFinished(); });
            QVERIFY(deck.pasteMedia());
            QVERIFY(deck.compressingImage());
            QVERIFY(!progress->property("visible").toBool());
            QTest::qWait(400);
            QVERIFY(!progress->property("visible").toBool());
            QTRY_VERIFY_WITH_TIMEOUT(progress->property("opened").toBool(), 1500);
            // The GUI event loop remains available while the worker is pending.
            QVERIFY(!naming->property("visible").toBool());
            if (cancel) {
                QVERIFY(QMetaObject::invokeMethod(progress, "close"));
                QTRY_VERIFY(!deck.compressingImage());
            }
            release.release();
            QTRY_VERIFY_WITH_TIMEOUT(!deck.compressingImage(), 5000);
            if (!cancel) {
                QTRY_VERIFY(naming->property("opened").toBool());
                QCOMPARE(requests.size(), 1);
                QVERIFY(!progress->property("visible").toBool());
                QVERIFY(QMetaObject::invokeMethod(naming, "close"));
                QTRY_VERIFY(!naming->property("visible").toBool());
            } else {
                pool->waitForDone();
                QCoreApplication::processEvents();
                QCOMPARE(requests.size(), 1); // Cancelled completion must not reopen it.
                QVERIFY(!naming->property("visible").toBool());
            }
        }
        const int slowShows = shown.size();
        QVERIFY(deck.pasteMedia());
        QTRY_VERIFY(naming->property("opened").toBool());
        QCOMPARE(requests.size(), 2);
        QCOMPARE(shown.size(), slowShows); // Fast compression never flashes the meter.
        QVERIFY(QMetaObject::invokeMethod(naming, "close"));
        QTRY_VERIFY(!naming->property("visible").toBool());
        QVERIFY(!deck.dirty());
        QVERIFY(!QDir(files.path() + "/images").exists());

        // Changing the document while work is queued must not paste into a new slide.
        QVERIFY(deck.pasteMedia());
        deck.editSource("# Changed while compressing");
        QTRY_VERIFY(!deck.compressingImage());
        QCOMPARE(requests.size(), 2);
        QVERIFY(!naming->property("visible").toBool());
        QVERIFY(deck.status().contains("slide changed"));
    }
    void componentVideoPlaysInTheEditor() {
        if (!qEnvironmentVariableIsSet("HYPE_GUI_TESTS"))
            QSKIP("Set HYPE_GUI_TESTS=1 with local multimedia access");
        QTemporaryDir files;
        QVERIFY(QDir().mkpath(files.path() + "/videos"));
        QProcess ffmpeg;
        ffmpeg.start("ffmpeg",
                     {"-v", "error", "-f", "lavfi", "-i", "color=c=blue:s=160x90:d=0.6", "-c:v",
                      "libx264", "-pix_fmt", "yuv420p", files.path() + "/videos/demo.mp4"});
        QVERIFY(ffmpeg.waitForFinished(30000));
        QCOMPARE(ffmpeg.exitCode(), 0);
        write(files.path() + "/talk.md", "<Row>\n<Video src=\"demo.mp4\" aspect=\"16:9\" "
                                         "autoplay=\"false\"/>\n<Text>Beside it</Text>\n</Row>\n");
        Deck deck;
        QQuickStyle::setStyle("Basic");
        qmlRegisterType<SlideItem>("Hype", 1, 0, "SlideCanvas");
        qmlRegisterType<AppTheme>("Hype", 1, 0, "AppTheme");
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("deck", &deck);
        engine.addImageProvider("slides", new Thumbnails(&deck));
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto window = qobject_cast<QQuickWindow *>(engine.rootObjects()[0]);
        QVERIFY(deck.loadPath(files.path() + "/talk.md"));
        // The player sits over the video's place in the row, not the middle of the slide.
        const QVariantMap media = deck.media();
        QVERIFY(media["video"].toBool());
        const QRectF rect = media["rect"].toRectF();
        QVERIFY2(rect.right() < 1000 && rect.width() > 400,
                 qPrintable(QString::number(rect.right())));
        auto player = window->findChild<QMediaPlayer *>("player");
        QVERIFY(player);
        window->requestActivate();
        QTRY_VERIFY(window->isActive());
        QVERIFY(QMetaObject::invokeMethod(window, "togglePresent"));
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_COMPARE(player->playbackState(), QMediaPlayer::PlayingState);
        QVERIFY(QMetaObject::invokeMethod(window, "togglePresent"));
    }
    void videoHoldsLastFrameAndReplays() {
        if (qEnvironmentVariable("HYPE_GUI_TESTS") == "0")
            QSKIP("HYPE_GUI_TESTS=0 skips the window-level tests");
        if (qEnvironmentVariable("QT_QUICK_BACKEND") == "software")
            QSKIP("Video pixel capture requires QT_QUICK_BACKEND=rhi");
        QTemporaryDir files;
        QVERIFY(QDir().mkpath(files.path() + "/videos"));
        QProcess ffmpeg;
        ffmpeg.start("ffmpeg", {"-v", "error", "-f", "lavfi", "-i",
            "color=c=blue:s=90x160:d=0.6", "-f", "lavfi", "-i",
            "color=c=red:s=90x160:d=0.6", "-filter_complex", "[0:v][1:v]concat=n=2:v=1:a=0",
            "-c:v", "libx264", "-pix_fmt", "yuv420p", files.path() + "/videos/demo.mp4"});
        QVERIFY(ffmpeg.waitForFinished(30000));
        QCOMPARE(ffmpeg.exitCode(), 0);
        write(files.path() + "/talk.md", "![fit background=blur autoplay=false](demo.mp4)\n---\n# Next");
        Deck deck;
        QQuickStyle::setStyle("Basic");
        qmlRegisterType<SlideItem>("Hype", 1, 0, "SlideCanvas");
        qmlRegisterType<AppTheme>("Hype", 1, 0, "AppTheme");
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("deck", &deck);
        engine.addImageProvider("slides", new Thumbnails(&deck));
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto window = qobject_cast<QQuickWindow *>(engine.rootObjects()[0]);
        QVERIFY(deck.loadPath(files.path() + "/talk.md"));
        auto player = window->findChild<QMediaPlayer *>("player");
        auto output = window->findChild<QQuickItem *>("videoOutput");
        QVERIFY(player && output && player->videoSink());
        window->requestActivate();
        QTRY_VERIFY(window->isActive());
        QVERIFY(QMetaObject::invokeMethod(window, "togglePresent"));
        auto frameColor = [&]() {
            const QImage frame = player->videoSink()->videoFrame().toImage();
            return frame.isNull() ? QColor() : frame.pixelColor(frame.width() / 2, frame.height() / 2);
        };
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_COMPARE(player->playbackState(), QMediaPlayer::PlayingState);
        QTRY_VERIFY(frameColor().blue() > 240);
        QTRY_COMPARE_WITH_TIMEOUT(player->mediaStatus(), QMediaPlayer::EndOfMedia, 10000);
        QCOMPARE(player->playbackState(), QMediaPlayer::StoppedState);
        QVERIFY(output->isVisible());
        // Reading the held frame back needs a real display: the offscreen platform shows the
        // video's texture but hands back black. Everything after this runs in both.
        if (QGuiApplication::platformName() != "offscreen") {
            auto heldColor = [&]() -> QColor {
                auto held = output->grabToImage();
                if (!held || !QTest::qWaitFor([&] { return !held->image().isNull(); }))
                    return {};
                return held->image().pixelColor(held->image().width() / 2, held->image().height() / 2);
            };
            QVERIFY2(heldColor().red() > 240, qPrintable(heldColor().name()));
            QTest::qWait(200);
            QVERIFY2(heldColor().red() > 240, qPrintable(heldColor().name()));
        } else {
            qInfo("Held-frame pixels are checked only on a real display.");
        }
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_COMPARE(player->playbackState(), QMediaPlayer::PlayingState);
        QTRY_VERIFY(frameColor().blue() > 240);
        QVERIFY(player->position() < 600);
        player->pause();
        deck.editSlide("![fit background=blur](demo.mp4)");
        QVERIFY(deck.savePath(files.path() + "/talk.md"));
        QTest::qWait(100);
        QCOMPARE(player->playbackState(), QMediaPlayer::PausedState);
        deck.select(1);
        QTRY_COMPARE(player->playbackState(), QMediaPlayer::StoppedState);
        QVERIFY(!output->isVisible());
        QVERIFY(!player->videoSink()->videoFrame().isValid());
    }
    void animatedImages() {
        if (qEnvironmentVariable("HYPE_GUI_TESTS") == "0")
            QSKIP("HYPE_GUI_TESTS=0 skips the window-level tests");
        QTemporaryDir files;
        QVERIFY(QDir().mkpath(files.path() + "/images"));
        QVERIFY(QFile::copy(QFINDTESTDATA("fixtures/animated.webp"),
                            files.path() + "/images/demo.webp"));
        QImage still(64, 48, QImage::Format_RGB32);
        still.fill(Qt::green);
        QVERIFY(still.save(files.path() + "/images/still.webp"));
        write(files.path() + "/talk.md",
              "![fit background=#123456](demo.webp)\n\n---\n\n![](still.webp)\n");
        Deck d;
        QVERIFY(d.loadPath(files.path() + "/talk.md"));
        QVERIFY(d.media()["animated"].toBool());
        // Animation's transparent frames must reveal the background, not its first frame.
        Thumbnails provider(&d);
        const QImage background =
            provider.requestImage(d.renderId(0) + "/background", nullptr, QSize(192, 108));
        QCOMPARE(background.pixelColor(96, 54), QColor("#123456"));
        const QImage thumbnail = provider.requestImage(d.renderId(0), nullptr, QSize(192, 108));
        QCOMPARE(thumbnail.pixelColor(96, 54), QColor(Qt::red));
        QQuickStyle::setStyle("Basic");
        qmlRegisterType<SlideItem>("Hype", 1, 0, "SlideCanvas");
        qmlRegisterType<AppTheme>("Hype", 1, 0, "AppTheme");
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("deck", &d);
        engine.addImageProvider("slides", new Thumbnails(&d));
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto window = qobject_cast<QQuickWindow *>(engine.rootObjects()[0]);
        auto loader = window->findChild<QObject *>("animationLoader");
        QVERIFY(loader);
        QTRY_VERIFY(loader->property("item").value<QObject *>());
        auto animation = loader->property("item").value<QObject *>();
        QTRY_COMPARE(animation->property("frameCount").toInt(), 3);
        const int frame = animation->property("currentFrame").toInt();
        QTRY_VERIFY(animation->property("currentFrame").toInt() != frame);
        animation->setProperty("paused", true);
        const int paused = animation->property("currentFrame").toInt();
        QTest::qWait(450);
        QCOMPARE(animation->property("currentFrame").toInt(), paused);
        // A placed animation hugs its corner of the small box, like the rendered slide.
        QCOMPARE(animation->property("horizontalAlignment").toInt(), int(Qt::AlignHCenter));
        d.editSlide("# Headline\n\n![position=bottom-right size=20%](demo.webp)");
        QTRY_COMPARE(animation->property("horizontalAlignment").toInt(), int(Qt::AlignRight));
        QCOMPARE(animation->property("verticalAlignment").toInt(), int(Qt::AlignBottom));
        d.editSlide("![fit background=#123456](demo.webp)");
        QTRY_COMPARE(animation->property("horizontalAlignment").toInt(), int(Qt::AlignHCenter));
        window->setProperty("markdown", true);
        QTRY_VERIFY(!loader->property("active").toBool());
        QTRY_VERIFY(!loader->property("item").value<QObject *>());
        window->setProperty("markdown", false);
        QTRY_VERIFY(loader->property("item").value<QObject *>());
        d.select(1);
        QVERIFY(!d.media()["animated"].toBool());
        QTRY_VERIFY(!loader->property("active").toBool());
        QTRY_VERIFY(!loader->property("item").value<QObject *>());
        d.select(0);
        d.editSlide("![fit autoplay=false](demo.webp)\n\n# Caption");
        QTRY_VERIFY(loader->property("item").value<QObject *>());
        animation = loader->property("item").value<QObject *>();
        QTRY_VERIFY(animation->property("paused").toBool());
        QVERIFY(!d.media()["span"].toBool());
        window->setProperty("presenting", true);
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_VERIFY(!animation->property("paused").toBool());
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_VERIFY(animation->property("paused").toBool());
    }
    void markdownFormatting() {
        QFile script(":/Markdown.js");
        QVERIFY(script.open(QIODevice::ReadOnly));
        QJSEngine engine;
        const auto loaded = engine.evaluate(QString::fromUtf8(script.readAll()).replace(".pragma library", ""));
        QVERIFY2(!loaded.isError(), qPrintable(loaded.toString()));
        const auto format = engine.globalObject().property("format");
        auto edit = [&](const QString &source, int start, int end, const QString &kind) {
            return format.call({source, start, end, kind});
        };
        auto bold = edit("# Hello world", 8, 13, "bold");
        QCOMPARE(bold.property("text").toString(), "# Hello **world**");
        QCOMPARE(bold.property("start").toInt(), 10);
        QCOMPARE(bold.property("end").toInt(), 15);
        auto italic = edit(bold.property("text").toString(), 10, 15, "italic");
        QCOMPARE(italic.property("text").toString(), "# Hello ***world***");
        auto plainBold = edit(italic.property("text").toString(), 11, 16, "italic");
        QCOMPARE(plainBold.property("text").toString(), bold.property("text").toString());
        QCOMPARE(edit("# Hello **world**", 10, 15, "bold").property("text").toString(), "# Hello world");
        auto underline = edit("# Hello world", 8, 13, "underline");
        QCOMPARE(underline.property("text").toString(), "# Hello _world_");
        QCOMPARE(underline.property("start").toInt(), 9);
        QCOMPARE(underline.property("end").toInt(), 14);
        QCOMPARE(edit("# Hello _world_", 9, 14, "underline").property("text").toString(), "# Hello world");
        QCOMPARE(edit("", 0, 0, "underline").property("text").toString(), "_underlined text_");
        QCOMPARE(edit("one\ntwo\nthree", 1, 8, "headline").property("text").toString(), "# one\n# two\nthree");
        QCOMPARE(edit("# one\n# two\nthree", 0, 12, "headline").property("text").toString(), "one\ntwo\nthree");
        QCOMPARE(edit("\nFollowing", 0, 0, "headline").property("text").toString(), "# Headline\nFollowing");
        const auto headline = edit("Hello world", 6, 11, "headline");
        QCOMPARE(headline.property("start").toInt(), 8);
        QCOMPARE(headline.property("end").toInt(), 13);
        const auto headlineCursor = edit("Hello world", 6, 6, "headline");
        QCOMPARE(headlineCursor.property("start").toInt(), 8);
        QCOMPARE(headlineCursor.property("end").toInt(), 8);
        const auto emptyHeadline = edit("", 0, 0, "headline");
        QCOMPARE(emptyHeadline.property("start").toInt(), 2);
        QCOMPARE(emptyHeadline.property("end").toInt(), 10);
        auto comment = edit("Private note", 0, 12, "comment");
        QCOMPARE(comment.property("text").toString(), "<!-- Private note -->");
        QCOMPARE(edit(comment.property("text").toString(), 5, 17, "comment").property("text").toString(), "Private note");
        const QString snippet = "```rust\nfn main() {}\n```";
        const QString fenced = edit(snippet, 0, snippet.size(), "code").property("text").toString();
        QCOMPARE(fenced, "````\n" + snippet + "\n````");
        QVERIFY(parseDeck(fenced + "\n---\n# Following").error.isEmpty());
        QCOMPARE(parseDeck(fenced + "\n---\n# Following").slides.size(), 2);
        auto empty = edit("", 0, 0, "bold");
        QCOMPARE(empty.property("text").toString(), "**bold text**");
        QCOMPARE(empty.property("start").toInt(), 2);
        QCOMPARE(empty.property("end").toInt(), 11);
    }
    void typingCodeInVisualEditorKeepsTheDeck() {
        if (qEnvironmentVariable("HYPE_GUI_TESTS") == "0")
            QSKIP("HYPE_GUI_TESTS=0 skips the window-level tests");
        QTemporaryDir files;
        const QString path = files.path() + "/presentation.md";
        const QString tail = "---\n# Following\n---\n# Last\n";
        write(path, "# Start\n---\n\n" + tail);
        Deck deck;
        QVERIFY(deck.loadPath(path));
        deck.select(1);
        QQuickStyle::setStyle("Basic");
        qmlRegisterType<SlideItem>("Hype", 1, 0, "SlideCanvas");
        qmlRegisterType<AppTheme>("Hype", 1, 0, "AppTheme");
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("deck", &deck);
        engine.addImageProvider("slides", new Thumbnails(&deck));
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        auto editor = window->findChild<QQuickItem *>("slideEditor");
        QVERIFY(editor);
        editor->forceActiveFocus();
        QTRY_VERIFY(editor->hasActiveFocus());
        const QString code = "```rust\nfn main() {}\n```";
        for (const QChar character : code) {
            QKeyEvent event(QEvent::KeyPress, character == '\n' ? Qt::Key_Return : 0,
                            Qt::NoModifier, QString(character));
            QCoreApplication::sendEvent(window, &event);
            QCOMPARE(deck.count(), 4);
            QVERIFY(deck.source().endsWith(tail));
        }
        QCOMPARE(editor->property("text").toString(), code);
        QCOMPARE(deck.slideText(), code);
        QTest::keyClick(window, Qt::Key_S, Qt::ControlModifier);
        QVERIFY(!deck.dirty());
        Deck reopened;
        QVERIFY(reopened.loadPath(path));
        QCOMPARE(reopened.count(), 4);
        QVERIFY(reopened.source().endsWith(tail));
        // Toolbar clicks preserve the editor selection and create one deck undo step.
        editor->setProperty("text", "Hello world");
        QVERIFY(QMetaObject::invokeMethod(editor, "select", Q_ARG(int, 6), Q_ARG(int, 11)));
        auto boldButton = window->findChild<QQuickItem *>("boldButton");
        QVERIFY(boldButton);
        const QPoint buttonPoint = boldButton->mapToScene(QPointF(boldButton->width() / 2, boldButton->height() / 2)).toPoint();
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, buttonPoint);
        QCOMPARE(deck.slideText(), QString("Hello **world**"));
        QVERIFY(editor->hasActiveFocus());
        QCOMPARE(editor->property("selectedText").toString(), QString("world"));
        deck.undo();
        QCOMPARE(deck.slideText(), QString("Hello world"));
        // The formatting hotkeys act on the same selection.
        QVERIFY(QMetaObject::invokeMethod(editor, "select", Q_ARG(int, 0), Q_ARG(int, 5)));
        QTest::keyClick(window, Qt::Key_I, Qt::ControlModifier);
        QCOMPARE(deck.slideText(), QString("*Hello* world"));
        QTest::keyClick(window, Qt::Key_B, Qt::ControlModifier);
        QCOMPARE(deck.slideText(), QString("***Hello*** world"));
        QTest::keyClick(window, Qt::Key_U, Qt::ControlModifier);
        QCOMPARE(deck.slideText(), QString("***_Hello_*** world"));
        deck.undo();
        deck.undo();
        deck.undo();
        QCOMPARE(deck.slideText(), QString("Hello world"));
        QVERIFY(QMetaObject::invokeMethod(editor, "select", Q_ARG(int, 0), Q_ARG(int, 11)));
        QVERIFY(QMetaObject::invokeMethod(window, "formatSlide", Q_ARG(QVariant, "code")));
        QCOMPARE(deck.slideText(), QString("```\nHello world\n```"));
        QCOMPARE(deck.count(), 4);
        QVERIFY(deck.source().endsWith(tail));
        QVERIFY(deck.savePath(path));
        // Complete slide breaks pasted into this editor resync its visible range.
        editor->setProperty("text", "# First pasted\n---\n# Second pasted");
        QCOMPARE(deck.count(), 5);
        QCOMPARE(editor->property("text").toString(), "# First pasted");
        editor->setProperty("text", "# First pasted and edited");
        QCOMPARE(deck.count(), 5);
        QCOMPARE(deck.slide(2).trimmed(), "# Second pasted");
        QVERIFY(deck.source().endsWith(tail));
        // The same toolbar formats the full document in Markdown mode.
        QVERIFY(QMetaObject::invokeMethod(window, "openMarkdown"));
        auto source = window->findChild<QQuickItem *>("sourceEditor");
        auto sourceBold = window->findChild<QQuickItem *>("source.boldButton");
        QVERIFY(source && sourceBold);
        QTRY_VERIFY(sourceBold->isVisible());
        const QString before = deck.source();
        const int at = before.indexOf("edited");
        QVERIFY(at >= 0);
        QVERIFY(QMetaObject::invokeMethod(source, "select", Q_ARG(int, at), Q_ARG(int, at + 6)));
        const QPoint sourcePoint = sourceBold->mapToScene(QPointF(sourceBold->width() / 2, sourceBold->height() / 2)).toPoint();
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, sourcePoint);
        QString bolded = before;
        bolded.replace(at, 6, "**edited**");
        QCOMPARE(deck.source(), bolded);
        QCOMPARE(source->property("text").toString(), bolded);
        QCOMPARE(source->property("selectedText").toString(), QString("edited"));
        QCOMPARE(deck.count(), 5);
    }
    void overviewMode() {
        if (qEnvironmentVariable("HYPE_GUI_TESTS") == "0")
            QSKIP("HYPE_GUI_TESTS=0 skips the window-level tests");
        QQuickStyle::setStyle("Basic");
        qmlRegisterType<SlideItem>("Hype", 1, 0, "SlideCanvas");
        qmlRegisterType<AppTheme>("Hype", 1, 0, "AppTheme");
        Deck d;
        QStringList slides;
        for (int i = 1; i <= 12; ++i)
            slides << QString("# S%1\n").arg(i);
        d.editSource(slides.join("\n---\n\n"));
        QCOMPARE(d.count(), 12);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("deck", &d);
        engine.addImageProvider("slides", new Thumbnails(&d));
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto window = qobject_cast<QQuickWindow *>(engine.rootObjects()[0]);
        QVERIFY(window);
        QTest::qWait(300);
        auto grid = window->findChild<QQuickItem *>("overviewGrid");
        auto list = window->findChild<QQuickItem *>("thumbnails");
        QVERIFY(grid && list);
        // Ctrl+M flips the overview on and off, returning to the mode it came from;
        // Ctrl+. flips the Markdown source.
        QCOMPARE(window->property("mode").toString(), QString("visual"));
        QTest::keyClick(window, Qt::Key_M, Qt::ControlModifier);
        QCOMPARE(window->property("mode").toString(), QString("overview"));
        QTest::keyClick(window, Qt::Key_M, Qt::ControlModifier);
        QCOMPARE(window->property("mode").toString(), QString("visual"));
        QTest::keyClick(window, Qt::Key_Period, Qt::ControlModifier);
        QCOMPARE(window->property("mode").toString(), QString("markdown"));
        QTest::keyClick(window, Qt::Key_M, Qt::ControlModifier);
        QCOMPARE(window->property("mode").toString(), QString("overview"));
        QTest::keyClick(window, Qt::Key_M, Qt::ControlModifier);
        QCOMPARE(window->property("mode").toString(), QString("markdown"));
        QTest::keyClick(window, Qt::Key_Period, Qt::ControlModifier);
        QCOMPARE(window->property("mode").toString(), QString("visual"));
        QTest::keyClick(window, Qt::Key_M, Qt::ControlModifier);
        QCOMPARE(window->property("mode").toString(), QString("overview"));
        // The header's two mode buttons do what their shortcuts do, one click each.
        auto click = [&](const char *name) {
            auto button = window->findChild<QQuickItem *>(name);
            QVERIFY(button);
            QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier,
                              button->mapToScene(QPointF(button->width() / 2, button->height() / 2)).toPoint());
        };
        click("overviewButton");
        QCOMPARE(window->property("mode").toString(), QString("visual"));
        click("modeButton");
        QCOMPARE(window->property("mode").toString(), QString("markdown"));
        click("modeButton");
        QCOMPARE(window->property("mode").toString(), QString("visual"));
        click("overviewButton");
        QCOMPARE(window->property("mode").toString(), QString("overview"));
        click("modeButton"); // From the overview, straight to the other editor.
        QCOMPARE(window->property("mode").toString(), QString("markdown"));
        click("overviewButton");
        QCOMPARE(window->property("mode").toString(), QString("overview"));
        QTRY_VERIFY(grid->isVisible());
        QVERIFY(!list->isVisible());
        QVERIFY(!window->findChild<QQuickItem *>("editorPane")->isVisible());
        QTRY_VERIFY(grid->property("columns").toInt() >= 2);
        const int columns = grid->property("columns").toInt();
        const double cellWidth = grid->property("cellWidth").toDouble(),
                     cellHeight = grid->property("cellHeight").toDouble();
        auto center = [&](int index) {
            return grid->mapToScene(QPointF((index % columns + 0.4) * cellWidth,
                                            (index / columns + 0.4) * cellHeight)).toPoint();
        };
        // Clicking selects, and the arrows move by slide and by row.
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, center(1));
        QCOMPARE(d.selected(), 1);
        QTest::keyClick(window, Qt::Key_Down);
        QCOMPARE(d.selected(), 1 + columns);
        QTest::keyClick(window, Qt::Key_Left);
        QCOMPARE(d.selected(), columns);
        QTest::keyClick(window, Qt::Key_Up);
        QCOMPARE(d.selected(), 0);
        // Page Down and Page Up jump five rows.
        QTest::keyClick(window, Qt::Key_PageDown);
        QCOMPARE(d.selected(), qMin(d.count() - 1, 5 * columns));
        QTest::keyClick(window, Qt::Key_PageUp);
        QCOMPARE(d.selected(), 0);
        // Ctrl+Down carries the slide a whole row.
        QTest::keyClick(window, Qt::Key_Down, Qt::ControlModifier);
        QCOMPARE(d.selected(), columns);
        QVERIFY(d.slide(columns).contains("# S1\n") || d.slide(columns).trimmed() == "# S1");
        d.undo();
        QVERIFY(d.slide(0).contains("# S1"));
        // Movement by five counts slides even in the grid; a range stays together.
        d.select(2);
        d.extendSelection(3);
        QTest::keyClick(window, Qt::Key_PageDown, Qt::ControlModifier);
        QCOMPARE(d.selectionFirst(), 7);
        QCOMPARE(d.selectionLast(), 8);
        QCOMPARE(d.slide(7).trimmed(), "# S3");
        QCOMPARE(d.slide(8).trimmed(), "# S4");
        QTest::keyClick(window, Qt::Key_PageUp, Qt::ControlModifier);
        QCOMPARE(d.selectionFirst(), 2);
        QCOMPARE(d.selectionLast(), 3);
        QTest::keyClick(window, Qt::Key_Home, Qt::ControlModifier);
        QCOMPARE(d.selectionFirst(), 0);
        QCOMPARE(d.selectionLast(), 1);
        QTest::keyClick(window, Qt::Key_End, Qt::ControlModifier);
        QCOMPARE(d.selectionFirst(), 10);
        QCOMPARE(d.selectionLast(), 11);
        QTest::keyClick(window, Qt::Key_PageDown, Qt::ControlModifier);
        QCOMPARE(d.selectionFirst(), 10);
        QCOMPARE(d.selectionLast(), 11);
        for (int i = 0; i < 4; ++i)
            d.undo();
        QCOMPARE(d.slide(2).trimmed(), "# S3");
        QCOMPARE(d.slide(3).trimmed(), "# S4");
        // Dragging a slide onto the left half of another drops it before that slide.
        d.select(0);
        const QPoint from = center(0), to = center(2) - QPoint(int(cellWidth * 0.3), 0);
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, from);
        for (int step = 1; step <= 20; ++step)
            QTest::mouseMove(window, from + (to - from) * step / 20, 10);
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, to);
        QCOMPARE(d.selected(), 1);
        QVERIFY(d.slide(0).contains("# S2"));
        QVERIFY(d.slide(1).contains("# S1"));
        QVERIFY(d.slide(2).contains("# S3"));
        // The slide menu opens from the overview too.
        QTest::mouseClick(window, Qt::RightButton, Qt::NoModifier, center(1));
        QTRY_VERIFY(window->property("popupOpen").toBool());
        if (qEnvironmentVariableIsSet("HYPE_MENU_SCREENSHOT")) {
            QTest::mouseMove(window, center(1) + QPoint(40, 20));
            QTest::qWait(300);
            QVERIFY(window->grabWindow().save(qEnvironmentVariable("HYPE_MENU_SCREENSHOT")));
        }
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!window->property("popupOpen").toBool());
        // The logo opens the shortcuts overlay too.
        auto logo = window->findChild<QQuickItem *>("hypeLogo");
        QVERIFY(logo);
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, logo->mapToScene(QPointF(logo->width() / 2, logo->height() / 2)).toPoint());
        QTRY_VERIFY(window->findChild<QObject *>("shortcutsOverlay")->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!window->property("popupOpen").toBool());
        // ? toggles the shortcuts overlay. (Ctrl+E and Ctrl+Shift+E open native save
        // dialogs, so they are not pressed here.)
        auto shortcuts = window->findChild<QObject *>("shortcutsOverlay");
        QVERIFY(shortcuts);
        QTest::keyClick(window, Qt::Key_Question, Qt::ShiftModifier);
        QTRY_VERIFY(shortcuts->property("opened").toBool());
        if (qEnvironmentVariableIsSet("HYPE_SHORTCUTS_SCREENSHOT")) {
            QTest::qWait(300);
            QVERIFY(window->grabWindow().save(qEnvironmentVariable("HYPE_SHORTCUTS_SCREENSHOT")));
        }
        QTest::keyClick(window, Qt::Key_Question, Qt::ShiftModifier, 50);
        QTRY_VERIFY(!shortcuts->property("visible").toBool());
        // Clicking a menu button again closes its menu.
        QTest::qWait(250); // Let the Escape above age past the press-to-dismiss window.
        auto fileButton = window->findChild<QQuickItem *>("fileButton");
        auto fileMenu = window->findChild<QObject *>("fileMenu");
        QVERIFY(fileButton && fileMenu);
        const QPoint filePoint = fileButton->mapToScene(QPointF(fileButton->width() / 2, fileButton->height() / 2)).toPoint();
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, filePoint);
        QTRY_VERIFY(fileMenu->property("opened").toBool());
        if (qEnvironmentVariableIsSet("HYPE_FILE_MENU_SCREENSHOT")) {
            QTest::qWait(300);
            QVERIFY(window->grabWindow().save(qEnvironmentVariable("HYPE_FILE_MENU_SCREENSHOT")));
        }
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, filePoint, 50);
        QTRY_VERIFY(!fileMenu->property("visible").toBool());
        QTest::qWait(250);
        QVERIFY(!fileMenu->property("visible").toBool());
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, filePoint);
        QTRY_VERIFY(fileMenu->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!window->property("popupOpen").toBool());
        // Enter opens the selected slide in Visual mode.
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(window->property("mode").toString(), QString("visual"));
        QTRY_VERIFY(list->isVisible());
        QCOMPARE(d.selected(), 1);
        // An opened presentation starts in the sidebar; a new one starts in the editor.
        auto slideEditor = window->findChild<QQuickItem *>("slideEditor");
        QVERIFY(slideEditor);
        emit d.opened(true);
        QTRY_VERIFY(list->hasActiveFocus());
        emit d.opened(false);
        QTRY_VERIFY(slideEditor->hasActiveFocus());
        QTRY_COMPARE(slideEditor->property("selectedText").toString(), d.slideText().trimmed().mid(2));
        emit d.opened(true);
        QTRY_VERIFY(list->hasActiveFocus());
        // A slide added from the sidebar is ready to type into.
        const int slidesBefore = d.count();
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        QCOMPARE(d.count(), slidesBefore + 1);
        QTRY_VERIFY(slideEditor->hasActiveFocus());
    }
    void visualOperations() {
        if (qEnvironmentVariable("HYPE_GUI_TESTS") == "0")
            QSKIP("HYPE_GUI_TESTS=0 skips the window-level tests");
        QQuickStyle::setStyle("Basic");
        qmlRegisterType<SlideItem>("Hype", 1, 0, "SlideCanvas");
        qmlRegisterType<AppTheme>("Hype", 1, 0, "AppTheme");
        Deck d;
        d.editSource("# One\n\n---\n\n# Two\n\n---\n\n# Three\n");
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("deck", &d);
        engine.addImageProvider("slides", new Thumbnails(&d));
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto window = qobject_cast<QQuickWindow *>(engine.rootObjects()[0]);
        QVERIFY(window);
        QTest::qWait(300);
        auto list = window->findChild<QQuickItem *>("thumbnails");
        QVERIFY(list);
        auto findFrame = [](auto &&self, QQuickItem *item, const QString &name) -> QQuickItem * {
            if (item->objectName() == name)
                return item;
            for (auto child : item->childItems())
                if (auto found = self(self, child, name))
                    return found;
            return nullptr;
        };
        auto currentFrame = findFrame(findFrame, list, "sidebarSlideFrame0");
        auto passiveFrame = findFrame(findFrame, list, "sidebarSlideFrame1");
        auto slideEditor = window->findChild<QQuickItem *>("slideEditor");
        auto editorFrame = window->findChild<QQuickItem *>("slideEditorFrame");
        QVERIFY(currentFrame && passiveFrame && slideEditor && editorFrame);
        list->forceActiveFocus();
        QTRY_VERIFY(list->hasActiveFocus());
        const QColor idleEditorBorder = editorFrame->property("focusStroke").value<QColor>();
        const QColor activeBorder = currentFrame->property("selectionStroke").value<QColor>();
        QCOMPARE(currentFrame->property("selectionStrokeWidth").toInt(), 3);
        slideEditor->forceActiveFocus();
        QTRY_VERIFY(slideEditor->hasActiveFocus());
        QCOMPARE(window->activeFocusItem(), slideEditor);
        const QColor focusedEditorBorder = editorFrame->property("focusStroke").value<QColor>();
        QVERIFY(focusedEditorBorder != idleEditorBorder);
        const QSize originalWindowSize = window->size();
        window->resize(originalWindowSize.width() - 80, originalWindowSize.height() - 40);
        QTest::qWait(50);
        const QImage resizedWindow = window->grabWindow();
        QVERIFY(!resizedWindow.isNull());
        const QPointF borderPoint =
            editorFrame->mapToScene(QPointF(editorFrame->width() / 2, 0.5)) *
            resizedWindow.devicePixelRatio();
        const QPoint borderPixel(qFloor(borderPoint.x()), qFloor(borderPoint.y()));
        QVERIFY(resizedWindow.rect().contains(borderPixel));
        QCOMPARE(resizedWindow.pixelColor(borderPixel).name(), focusedEditorBorder.name());
        window->resize(originalWindowSize);
        const QColor editingBorder = currentFrame->property("selectionStroke").value<QColor>();
        QVERIFY(editingBorder != activeBorder);
        QVERIFY(editingBorder != passiveFrame->property("selectionStroke").value<QColor>());
        QCOMPARE(currentFrame->property("selectionStrokeWidth").toInt(), 2);
        QCOMPARE(passiveFrame->property("selectionStrokeWidth").toInt(), 1);
        QCOMPARE(d.selected(), 0);
        list->forceActiveFocus();
        QTRY_VERIFY(list->hasActiveFocus());
        QCOMPARE(editorFrame->property("focusStroke").value<QColor>(), idleEditorBorder);
        QCOMPARE(currentFrame->property("selectionStroke").value<QColor>(), activeBorder);
        const double slideStep = list->property("slideStep").toDouble();
        auto a = list->mapToScene(QPointF(100, 50)).toPoint(),
             b = list->mapToScene(QPointF(100, 2 * slideStep + 90)).toPoint();
        // Hovering a thumbnail names its slide.
        QTest::mouseMove(window, b);
        QTRY_COMPARE(list->property("hoveredSlide").toInt(), 2);
        QTest::mouseMove(window, a);
        QTRY_COMPARE(list->property("hoveredSlide").toInt(), 0);
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, a);
        for (int step = 1; step <= 20; ++step)
            QTest::mouseMove(window, a + (b - a) * step / 20, 10);
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, b);
        QCOMPARE(d.selected(), 2);
        QVERIFY(d.slide(2).contains("# One"));
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, b);
        for (int step = 1; step <= 20; ++step)
            QTest::mouseMove(window, b + (a - b) * step / 20, 10);
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, a);
        QCOMPARE(d.selected(), 0);
        QVERIFY(d.slide(0).contains("# One"));
        d.undo();
        QCOMPARE(d.selected(), 2);
        QTest::keyClick(window, Qt::Key_D, Qt::ControlModifier);
        QCOMPARE(d.count(), 4);
        QVERIFY(d.slide(3).contains("# One"));
        QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
        QCOMPARE(d.count(), 5);
        QVERIFY(d.slideSource().trimmed().isEmpty());
        d.undo();
        QCOMPARE(d.count(), 4);
        d.undo();
        QCOMPARE(d.count(), 3);
        d.undo();
        QVERIFY(d.slide(0).contains("# One"));
        QTemporaryDir pasted;
        QVERIFY(d.savePath(pasted.path() + "/talk.md"));
        QImage clipboardImage(12, 12, QImage::Format_RGB32);
        clipboardImage.fill(Qt::green);
        QApplication::clipboard()->setImage(clipboardImage);
        auto pasteTarget = window->findChild<QQuickItem *>("stage");
        pasteTarget->forceActiveFocus();
        auto pasteDialog = window->findChild<QObject *>("pasteDialog");
        auto pasteName = window->findChild<QQuickItem *>("pasteName");
        QVERIFY(pasteDialog && pasteName);
        auto submitName = [&](const QString &name) {
            QTRY_VERIFY(pasteDialog->property("opened").toBool());
            QVERIFY(pasteName->hasActiveFocus());
            pasteName->setProperty("text", name);
            QTest::keyClick(window, Qt::Key_Return);
            QTRY_VERIFY(!pasteDialog->property("visible").toBool());
        };
        QTest::keyClick(window, Qt::Key_V, Qt::ControlModifier);
        QTRY_VERIFY(pasteDialog->property("opened").toBool());
        auto frame = window->findChild<QQuickItem *>("slideFrame");
        auto popupItem = pasteDialog->property("contentItem").value<QQuickItem *>();
        QVERIFY(frame && popupItem);
        const QPointF frameCenter =
            frame->mapToScene(QPointF(frame->width() / 2, frame->height() / 2));
        const QPointF popupCenter =
            popupItem->mapToScene(QPointF(popupItem->width() / 2, popupItem->height() / 2));
        QVERIFY(QLineF(frameCenter, popupCenter).length() < 2);
        const QSize previousSize = window->size();
        window->resize(previousSize.width() + 120, previousSize.height() + 100);
        QTRY_VERIFY(QLineF(frame->mapToScene(QPointF(frame->width() / 2, frame->height() / 2)),
            popupItem->mapToScene(QPointF(popupItem->width() / 2, popupItem->height() / 2))).length() < 2);
        window->resize(previousSize);
        const int pasteSlide = d.selected();
        QTest::keyClick(window, Qt::Key_PageDown);
        QCOMPARE(d.selected(), pasteSlide);
        QTest::keyClick(window, Qt::Key_Period, Qt::ControlModifier);
        QVERIFY(!window->property("markdown").toBool());
        if (qEnvironmentVariableIsSet("HYPE_PASTE_SCREENSHOT")) {
            QTest::qWait(100);
            QVERIFY(window->grabWindow().save(qEnvironmentVariable("HYPE_PASTE_SCREENSHOT")));
        }
        submitName("canvas");
        QCOMPARE(parseMedia(d.slideSource(), pasted.path()).file, "canvas.png");
        QTRY_VERIFY(pasteTarget->hasActiveFocus());
        const QString beforeCancel = d.source();
        QTest::keyClick(window, Qt::Key_V, Qt::ControlModifier);
        QTRY_VERIFY(pasteDialog->property("opened").toBool());
        pasteName->setProperty("text", "canvas");
        QTest::keyClick(window, Qt::Key_Return);
        QVERIFY(pasteDialog->property("visible").toBool());
        QVERIFY(pasteDialog->property("error").toString().contains("already exists"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!pasteDialog->property("visible").toBool());
        QTRY_VERIFY(pasteTarget->hasActiveFocus());
        QCOMPARE(d.source(), beforeCancel);
        auto slideText = window->findChild<QQuickItem *>("slideEditor");
        slideText->forceActiveFocus();
        QTest::keyClick(window, Qt::Key_V, Qt::ControlModifier);
        submitName("slide editor");
        QCOMPARE(parseMedia(d.slideSource(), pasted.path()).file, "slide editor.png");
        QVERIFY(QMetaObject::invokeMethod(window, "openMarkdown"));
        QTest::qWait(50);
        QTest::keyClick(window, Qt::Key_V, Qt::ControlModifier);
        submitName("document editor");
        QCOMPARE(parseMedia(d.slideSource(), pasted.path()).file, "document editor.png");
        auto documentText = window->findChild<QQuickItem *>("sourceEditor");
        documentText->forceActiveFocus();
        QApplication::clipboard()->setText("ordinary paste");
        QTest::keyClick(window, Qt::Key_V, Qt::ControlModifier);
        QVERIFY(d.source().contains("ordinary paste"));
        window->requestActivate();
        QTRY_VERIFY(window->isActive());
        QTest::keyClick(window, Qt::Key_Period, Qt::ControlModifier);
        QString trial = QFINDTESTDATA("../trials/rails-world-2023/presentation.md");
        if (!trial.isEmpty()) {
            QVERIFY(d.loadPath(trial));
            d.select(48);
            auto player = window->findChild<QObject *>("player");
            QVERIFY(player);
            QVERIFY(QMetaObject::invokeMethod(player, "play"));
            QTRY_COMPARE_WITH_TIMEOUT(player->property("playbackState").toInt(), 1, 10000);
            d.select(49);
            QTRY_COMPARE(player->property("playbackState").toInt(), 0);
        }
        QString many;
        for (int i = 0; i < 40; ++i)
            many += (i ? "\n\n---\n\n" : "") + QString("# Slide %1").arg(i);
        many += "\n";
        d.editSource(many);
        d.select(0);
        QTest::qWait(100);
        const auto dragStart = list->mapToScene(QPointF(100, 50)).toPoint();
        const auto dragEnd = list->mapToScene(QPointF(100, list->height() - 10)).toPoint();
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, dragStart);
        for (int step = 1; step <= 20; ++step)
            QTest::mouseMove(window, dragStart + (dragEnd - dragStart) * step / 20, 10);
        QTRY_VERIFY_WITH_TIMEOUT(list->property("contentY").toDouble() > 900, 5000);
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, dragEnd);
        QVERIFY(d.selected() > 5);
        QCOMPARE(d.slideSource().trimmed(), "# Slide 0");
        QCOMPARE(d.count(), 40);
        d.undo();
        QCOMPARE(d.source(), many);
        QCOMPARE(d.selected(), 0);
        auto stage = window->findChild<QQuickItem *>("stage");
        stage->forceActiveFocus();
        QTest::keyClick(window, Qt::Key_Down, Qt::ControlModifier);
        QCOMPARE(d.selected(), 1);
        QCOMPARE(d.slideSource().trimmed(), "# Slide 0");
        QTest::keyClick(window, Qt::Key_Right, Qt::ControlModifier);
        QCOMPARE(d.selected(), 2);
        QCOMPARE(d.slideSource().trimmed(), "# Slide 0");
        QTest::keyClick(window, Qt::Key_Up, Qt::ControlModifier);
        QCOMPARE(d.selected(), 1);
        QTest::keyClick(window, Qt::Key_Left, Qt::ControlModifier);
        QCOMPARE(d.selected(), 0);
        QCOMPARE(d.source(), many);
        QTest::keyClick(window, Qt::Key_PageDown, Qt::ControlModifier);
        QCOMPARE(d.selected(), 5);
        QCOMPARE(d.slideSource().trimmed(), "# Slide 0");
        QTest::keyClick(window, Qt::Key_PageUp, Qt::ControlModifier);
        QCOMPARE(d.selected(), 0);
        QTest::keyClick(window, Qt::Key_End, Qt::ControlModifier);
        QCOMPARE(d.selected(), d.count() - 1);
        QTest::keyClick(window, Qt::Key_Home, Qt::ControlModifier);
        QCOMPARE(d.selected(), 0);
        QCOMPARE(d.source(), many);
        QTest::keyClick(window, Qt::Key_Up, Qt::ControlModifier);
        QCOMPARE(d.selected(), 0);
        QCOMPARE(d.source(), many);
        d.select(d.count() - 1);
        QTest::keyClick(window, Qt::Key_Down, Qt::ControlModifier);
        QCOMPARE(d.selected(), d.count() - 1);
        QCOMPARE(d.source(), many);
        d.select(0);
        QTest::keyClick(window, Qt::Key_Down, Qt::ShiftModifier);
        QCOMPARE(d.selectionCount(), 2);
        QTest::keyClick(window, Qt::Key_Right, Qt::ShiftModifier);
        QCOMPARE(d.selectionCount(), 3);
        QCOMPARE(d.selected(), 2);
        QTest::keyClick(window, Qt::Key_Up, Qt::ShiftModifier);
        QCOMPARE(d.selectionCount(), 2);
        QTest::keyClick(window, Qt::Key_Left, Qt::ShiftModifier);
        QCOMPARE(d.selectionCount(), 1);
        QCOMPARE(d.source(), many);
        QTest::qWait(100);
        const auto thirdSlide = list->mapToScene(QPointF(100, 2 * slideStep + 50)).toPoint();
        QTest::mouseClick(window, Qt::LeftButton, Qt::ShiftModifier, thirdSlide);
        QCOMPARE(d.selectionFirst(), 0);
        QCOMPARE(d.selectionLast(), 2);
        QCOMPARE(d.source(), many);
        QVERIFY(list->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Down, Qt::ControlModifier);
        QCOMPARE(d.selectionFirst(), 1);
        QCOMPARE(d.selectionLast(), 3);
        QCOMPARE(d.slide(1).trimmed(), "# Slide 0");
        d.undo();
        QCOMPARE(d.source(), many);
        QCOMPARE(d.selectionCount(), 3);
        const auto groupStart = list->mapToScene(QPointF(100, slideStep + 50)).toPoint();
        const auto groupEnd = list->mapToScene(QPointF(100, 4 * slideStep - 30)).toPoint();
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, groupStart);
        for (int step = 1; step <= 20; ++step)
            QTest::mouseMove(window, groupStart + (groupEnd - groupStart) * step / 20, 10);
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, groupEnd);
        QCOMPARE(d.selectionFirst(), 1);
        QCOMPARE(d.selectionLast(), 3);
        QCOMPARE(d.slide(1).trimmed(), "# Slide 0");
        QCOMPARE(d.slide(2).trimmed(), "# Slide 1");
        QCOMPARE(d.slide(3).trimmed(), "# Slide 2");
        d.undo();
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, groupStart);
        QCOMPARE(d.selectionCount(), 1);
        QCOMPARE(d.selected(), 1);
        d.select(0);
        QTest::keyClick(window, Qt::Key_Right);
        QCOMPARE(d.selected(), 1);
        QTest::keyClick(window, Qt::Key_Left);
        QCOMPARE(d.selected(), 0);
        QTest::keyClick(window, Qt::Key_Down);
        QCOMPARE(d.selected(), 1);
        QTest::keyClick(window, Qt::Key_Up);
        QCOMPARE(d.selected(), 0);
        QTest::keyClick(window, Qt::Key_PageDown);
        QCOMPARE(d.selected(), 5);
        QTest::keyClick(window, Qt::Key_PageUp);
        QCOMPARE(d.selected(), 0);
        d.select(2);
        QTest::keyClick(window, Qt::Key_PageUp);
        QCOMPARE(d.selected(), 0);
        d.select(d.count() - 3);
        QTest::keyClick(window, Qt::Key_PageDown);
        QCOMPARE(d.selected(), d.count() - 1);
        QTest::keyClick(window, Qt::Key_End);
        QCOMPARE(d.selected(), d.count() - 1);
        QTest::keyClick(window, Qt::Key_PageDown);
        QCOMPARE(d.selected(), d.count() - 1);
        QTest::keyClick(window, Qt::Key_Home);
        QCOMPARE(d.selected(), 0);
        QTest::qWait(100);
        auto point = list->mapToScene(QPointF(100, 70));
        auto wheel = [&](int angle, int pixels = 0) {
            QWheelEvent event(point, window->mapToGlobal(point.toPoint()), QPoint(0, pixels),
                              QPoint(0, angle), Qt::NoButton, Qt::NoModifier,
                              pixels ? Qt::ScrollUpdate : Qt::NoScrollPhase, false);
            QCoreApplication::sendEvent(window, &event);
        };
        QPointingDevice touchpad(
            "Test touchpad", 1001, QInputDevice::DeviceType::TouchPad,
            QPointingDevice::PointerType::Finger,
            QInputDevice::Capability::Position | QInputDevice::Capability::Scroll, 5, 0);
        QWheelEvent touchpadWheel(point, window->mapToGlobal(point.toPoint()),
                                  QPoint(0, -qRound(slideStep)), QPoint(0, -120), Qt::NoButton,
                                  Qt::NoModifier, Qt::ScrollUpdate, false,
                                  Qt::MouseEventSynthesizedBySystem, &touchpad);
        QCoreApplication::sendEvent(window, &touchpadWheel);
        QCOMPARE(d.selected(), 1);
        QWheelEvent pixelWheel(point, window->mapToGlobal(point.toPoint()),
                               QPoint(0, -qRound(slideStep)), QPoint(), Qt::NoButton,
                               Qt::NoModifier, Qt::ScrollUpdate, false,
                               Qt::MouseEventSynthesizedBySystem, &touchpad);
        QCoreApplication::sendEvent(window, &pixelWheel);
        QCOMPARE(d.selected(), 2);
        d.select(0);
        QTest::qWait(60);
        wheel(-120);
        QCOMPARE(d.selected(), 1);
        wheel(-120);
        wheel(-120);
        wheel(-60);
        QCOMPARE(d.selected(), 3);
        wheel(-60);
        QCOMPARE(d.selected(), 4);
        wheel(120);
        QCOMPARE(d.selected(), 3);
        wheel(-120, -17);
        QCOMPARE(d.selected(), 4);
        wheel(12000);
        QCOMPARE(d.selected(), 0);
        wheel(-12000);
        QCOMPARE(d.selected(), d.count() - 1);
        QTest::qWait(60);
        QVERIFY(list->property("contentY").toDouble() > 0);
        d.select(20);
        auto editor = window->findChild<QQuickItem *>("slideEditor");
        QVERIFY(editor && editor->isVisible() && stage->isVisible());
        editor->forceActiveFocus();
        QVERIFY(editor->hasActiveFocus());
        const QString beforeJump = d.source();
        const QString editText = editor->property("text").toString();
        const int lineEnd = editText.indexOf('\n') < 0 ? editText.size() : editText.indexOf('\n');
        QVERIFY(lineEnd > 2);
        editor->setProperty("cursorPosition", 2);
        QTest::keyClick(window, Qt::Key_End);
        QCOMPARE(d.selected(), 20);
        QCOMPARE(editor->property("cursorPosition").toInt(), lineEnd);
        QTest::keyClick(window, Qt::Key_Home);
        QCOMPARE(d.selected(), 20);
        QCOMPARE(editor->property("cursorPosition").toInt(), 0);
        QCOMPARE(d.source(), beforeJump);
        d.select(20);
        const QString beforeTab = d.source();
        QTest::keyClick(window, Qt::Key_Tab);
        QVERIFY(list->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Tab);
        QVERIFY(editor->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Tab, Qt::ShiftModifier);
        QVERIFY(list->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Tab, Qt::ShiftModifier);
        QVERIFY(editor->hasActiveFocus());
        QCOMPARE(d.source(), beforeTab);
        QCOMPARE(editor->property("text").toString(), d.slideText());
        QVERIFY(editor->mapToScene(QPointF()).y() >=
                stage->mapToScene(QPointF(0, stage->height())).y());
        QString before = d.slideText();
        QTest::keyClick(window, Qt::Key_End, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_X);
        QCOMPARE(d.slideSource().trimmed(), (before + "x").trimmed());
        QTest::keyClick(window, Qt::Key_Return);
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(editor->property("text").toString(), before + "x\n\n");
        QTest::keyClick(window, Qt::Key_Y);
        QCOMPARE(editor->property("text").toString(), before + "x\n\ny");
        QCOMPARE(d.slideText(), before + "x\n\ny");
        QCOMPARE(editor->property("cursorPosition").toInt(), d.slideText().size());
        QString edited = d.source();
        d.select(21); // Selection while editing must not write the new slide over the old one.
        QCOMPARE(d.source(), edited);
        QCOMPARE(editor->property("text").toString(), d.slideText());
        QCOMPARE(editor->property("cursorPosition").toInt(), 0);
        int selected = d.selected();
        const QString beforeShift = d.source();
        QTest::keyClick(window, Qt::Key_Right, Qt::ShiftModifier);
        QCOMPARE(d.selected(), selected);
        QCOMPARE(d.source(), beforeShift);
        QVERIFY(editor->property("selectedText").toString().size() > 0);
        QTest::keyClick(window, Qt::Key_Right);
        QCOMPARE(d.selected(), selected);
        QTest::keyClick(window, Qt::Key_Down);
        QCOMPARE(d.selected(), selected);
        QTest::keyClick(window, Qt::Key_Up);
        QCOMPARE(d.selected(), selected);
        QTest::keyClick(window, Qt::Key_PageDown);
        QCOMPARE(d.selected(), selected);
        QTest::keyClick(window, Qt::Key_PageUp);
        QCOMPARE(d.selected(), selected);
        const QString beforeToggle = d.source();
        editor->setProperty("cursorPosition", 0);
        QTest::keyClick(window, Qt::Key_Right, Qt::ControlModifier);
        QCOMPARE(d.selected(), selected);
        QVERIFY(editor->property("cursorPosition").toInt() > 0);
        QTest::keyClick(window, Qt::Key_Left, Qt::ControlModifier);
        QCOMPARE(d.selected(), selected);
        QCOMPARE(editor->property("cursorPosition").toInt(), 0);
        QTest::keyClick(window, Qt::Key_Down, Qt::ControlModifier);
        QCOMPARE(d.selected(), selected + 1);
        QTest::keyClick(window, Qt::Key_PageDown, Qt::ControlModifier);
        QCOMPARE(d.selected(), selected + 6);
        QTest::keyClick(window, Qt::Key_Up, Qt::ControlModifier);
        QCOMPARE(d.selected(), selected + 5);
        QTest::keyClick(window, Qt::Key_PageUp, Qt::ControlModifier);
        QCOMPARE(d.selected(), selected);
        QTest::keyClick(window, Qt::Key_Down, Qt::ControlModifier | Qt::KeypadModifier);
        QCOMPARE(d.selected(), selected + 1);
        QTest::keyClick(window, Qt::Key_PageUp, Qt::ControlModifier | Qt::KeypadModifier);
        QCOMPARE(d.selected(), selected - 4);
        QTest::keyClick(window, Qt::Key_PageDown, Qt::ControlModifier | Qt::KeypadModifier);
        QTest::keyClick(window, Qt::Key_Up, Qt::ControlModifier | Qt::KeypadModifier);
        QCOMPARE(d.selected(), selected);
        QVERIFY(editor->hasActiveFocus());
        const int cursorBeforeToggle = editor->property("cursorPosition").toInt();
        QTest::keyClick(window, Qt::Key_Period, Qt::ControlModifier);
        QVERIFY(window->property("markdown").toBool());
        auto source = window->findChild<QQuickItem *>("sourceEditor");
        auto sourceFrame = window->findChild<QQuickItem *>("sourceEditorFrame");
        QVERIFY(source && sourceFrame && source->isVisible() && source->hasActiveFocus());
        const QColor focusedSourceBorder = sourceFrame->property("focusStroke").value<QColor>();
        QTest::keyClick(window, Qt::Key_Tab);
        QVERIFY(list->hasActiveFocus());
        QVERIFY(sourceFrame->property("focusStroke").value<QColor>() != focusedSourceBorder);
        QTest::keyClick(window, Qt::Key_Tab);
        QVERIFY(source->hasActiveFocus());
        QCOMPARE(sourceFrame->property("focusStroke").value<QColor>(), focusedSourceBorder);
        QTest::keyClick(window, Qt::Key_Tab, Qt::ShiftModifier);
        QVERIFY(list->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Tab, Qt::ShiftModifier);
        QVERIFY(source->hasActiveFocus());
        QCOMPARE(d.source(), beforeToggle);
        QVERIFY(!stage->isVisible());
        QCOMPARE(source->property("text").toString(), d.source());
        const int sourceCursor =
            d.sourcePosition() + d.slideSource().indexOf(d.slideText()) + cursorBeforeToggle;
        QCOMPARE(source->property("cursorPosition").toInt(), sourceCursor);
        QTest::qWait(60);
        auto scroll = window->findChild<QObject *>("sourceScroll");
        auto flick = scroll->property("contentItem").value<QObject *>();
        QRectF rect;
        QVERIFY(QMetaObject::invokeMethod(source, "positionToRectangle", Q_RETURN_ARG(QRectF, rect),
                                          Q_ARG(int, sourceCursor)));
        QVERIFY(rect.top() >= flick->property("contentY").toDouble());
        QVERIFY(rect.bottom() <=
                flick->property("contentY").toDouble() + flick->property("height").toDouble());
        QCOMPARE(d.source(), beforeToggle);
        auto dividerVisible = [&] {
            int start = d.sourcePosition();
            if (start <= 0)
                return false;
            int divider = d.source().lastIndexOf('\n', start - 2) + 1;
            if (d.source().mid(divider, 3) != "---")
                return false;
            QRectF dividerRect;
            if (!QMetaObject::invokeMethod(source, "positionToRectangle",
                                           Q_RETURN_ARG(QRectF, dividerRect),
                                           Q_ARG(int, divider + 1)))
                return false;
            double y = dividerRect.y() - flick->property("contentY").toDouble();
            return y >= source->property("topPadding").toDouble() + 2 &&
                   y + dividerRect.height() <= flick->property("height").toDouble() -
                                                   source->property("bottomPadding").toDouble() - 2;
        };
        // A caret rectangle can fit at the edge even when Qt clips the text glyphs.
        auto dividerPainted = [&](int position) {
            QRectF dividerRect;
            if (!QMetaObject::invokeMethod(source, "positionToRectangle",
                                           Q_RETURN_ARG(QRectF, dividerRect),
                                           Q_ARG(int, position + 1)))
                return false;
            QImage image = window->grabWindow();
            QPointF scene = source->mapToScene(QPointF(dividerRect.x() - 10, dividerRect.y()));
            int x = qRound(scene.x() * image.devicePixelRatio());
            int y = qRound(scene.y() * image.devicePixelRatio());
            int height = qRound(dividerRect.height() * image.devicePixelRatio());
            if (x < 0 || y < 0 || x + 80 >= image.width() || y + height >= image.height())
                return false;
            QColor background = image.pixelColor(x + 80, y + height / 2);
            int ink = 0;
            for (int row = y; row < y + height; ++row)
                for (int col = x; col < x + 36; ++col) {
                    QColor pixel = image.pixelColor(col, row);
                    if (qAbs(pixel.red() - background.red()) > 40 ||
                        qAbs(pixel.green() - background.green()) > 40 ||
                        qAbs(pixel.blue() - background.blue()) > 40)
                        ++ink;
                }
            return ink > 6;
        };
        QTest::keyClick(window, Qt::Key_Home, Qt::ControlModifier);
        QCOMPARE(source->property("cursorPosition").toInt(), 0);
        QTest::keyClick(window, Qt::Key_PageDown);
        QVERIFY(source->property("cursorPosition").toInt() > 0);
        QVERIFY(flick->property("contentY").toDouble() > 0);
        QTest::keyClick(window, Qt::Key_PageUp);
        QCOMPARE(source->property("cursorPosition").toInt(), 0);
        QTest::keyClick(window, Qt::Key_Right);
        QTest::keyClick(window, Qt::Key_End);
        QCOMPARE(source->property("cursorPosition").toInt(), d.source().indexOf('\n'));
        QTest::keyClick(window, Qt::Key_Home);
        QCOMPARE(source->property("cursorPosition").toInt(), 0);
        QTest::keyClick(window, Qt::Key_End, Qt::ControlModifier);
        QCOMPARE(source->property("cursorPosition").toInt(), d.source().size());
        QTest::keyClick(window, Qt::Key_Home, Qt::ControlModifier);
        double visibleSlideY = flick->property("contentY").toDouble();
        QTest::keyClick(window, Qt::Key_Down, Qt::ControlModifier);
        QCOMPARE(d.selected(), 1);
        QCOMPARE(source->property("cursorPosition").toInt(), d.sourcePosition() + 1);
        QTRY_VERIFY(dividerVisible());
        QCOMPARE(flick->property("contentY").toDouble(), visibleSlideY);
        const int wordStart = source->property("cursorPosition").toInt();
        QTest::keyClick(window, Qt::Key_Right, Qt::ControlModifier);
        QCOMPARE(d.selected(), 1);
        QVERIFY(source->property("cursorPosition").toInt() > wordStart);
        QTest::keyClick(window, Qt::Key_Left, Qt::ControlModifier);
        QCOMPARE(d.selected(), 1);
        QCOMPARE(source->property("cursorPosition").toInt(), wordStart);
        QTest::keyClick(window, Qt::Key_Down, Qt::ControlModifier);
        QCOMPARE(d.selected(), 2);
        QTest::keyClick(window, Qt::Key_PageDown, Qt::ControlModifier);
        QCOMPARE(d.selected(), 7);
        QCOMPARE(source->property("cursorPosition").toInt(), d.sourcePosition() + 1);
        QTRY_VERIFY(dividerVisible());
        QTest::keyClick(window, Qt::Key_PageDown, Qt::ControlModifier);
        QCOMPARE(d.selected(), 12);
        QRectF endDivider;
        QVERIFY(QMetaObject::invokeMethod(source, "positionToRectangle",
                                          Q_RETURN_ARG(QRectF, endDivider),
                                          Q_ARG(int, d.sourceEndPosition() + 1)));
        double neededY = endDivider.y() + endDivider.height() +
                         source->property("bottomPadding").toDouble() + 2 -
                         flick->property("height").toDouble();
        QTRY_VERIFY(qAbs(flick->property("contentY").toDouble() - neededY) < 2);
        QTRY_VERIFY(dividerVisible());
        QTRY_VERIFY(dividerPainted(d.sourceEndPosition()));
        QTest::keyClick(window, Qt::Key_PageUp, Qt::ControlModifier);
        QCOMPARE(d.selected(), 7);
        QTest::keyClick(window, Qt::Key_PageDown, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_PageDown, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_PageDown, Qt::ControlModifier);
        QCOMPARE(d.selected(), 22);
        QTest::keyClick(window, Qt::Key_PageUp, Qt::ControlModifier);
        QCOMPARE(d.selected(), 17);
        QTRY_VERIFY(dividerVisible());
        QTRY_VERIFY(dividerPainted(d.source().lastIndexOf('\n', d.sourcePosition() - 2) + 1));
        QTest::keyClick(window, Qt::Key_PageUp, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_PageUp, Qt::ControlModifier);
        QCOMPARE(d.selected(), 7);
        QTest::keyClick(window, Qt::Key_Up, Qt::ControlModifier);
        QCOMPARE(d.selected(), 6);
        QTest::keyClick(window, Qt::Key_Up, Qt::ControlModifier);
        QCOMPARE(d.selected(), 5);
        QTest::keyClick(window, Qt::Key_PageUp, Qt::ControlModifier);
        QCOMPARE(d.selected(), 0);
        QTest::keyClick(window, Qt::Key_PageDown, Qt::ControlModifier | Qt::KeypadModifier);
        QCOMPARE(d.selected(), 5);
        QCOMPARE(source->property("cursorPosition").toInt(), d.sourcePosition() + 1);
        QTRY_VERIFY(dividerVisible());
        QVERIFY(source->hasActiveFocus());
        QCOMPARE(d.source(), beforeToggle);
        QTest::qWait(60);
        auto sourceFlick = window->findChild<QQuickItem *>("sourceFlick");
        QPointF sourcePoint = sourceFlick->mapToScene(QPointF(100, 100));
        double initialScroll = flick->property("contentY").toDouble();
        QWheelEvent textWheel(sourcePoint, window->mapToGlobal(sourcePoint.toPoint()), QPoint(),
                              QPoint(0, -120), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase,
                              false);
        QCoreApplication::sendEvent(window, &textWheel);
        QCOMPARE(flick->property("contentY").toDouble(), initialScroll + 180);
        QCOMPARE(d.source(), beforeToggle);

        QTest::keyClick(window, Qt::Key_Period, Qt::ControlModifier);
        QVERIFY(!window->property("markdown").toBool());
        QVERIFY(stage->isVisible() && editor->isVisible());
        QVERIFY(editor->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Space, Qt::ControlModifier);
        QVERIFY(window->property("presenting").toBool());
        QVERIFY(!window->findChild<QQuickItem *>("editorPane")->isVisible());
        QVERIFY(stage->isVisible());
        QVERIFY2(!window->findChild<QQuickWindow *>("presenterWindow")->isVisible(),
                 "Presenter View opened on the only screen, covering the slides");
        QTest::keyClick(window, Qt::Key_Space, Qt::ControlModifier);
        QVERIFY(!window->property("presenting").toBool());
        QVERIFY(editor->isVisible());
        QVERIFY(d.count() > 1);
        d.select(d.count() - 1);
        QTest::keyClick(window, Qt::Key_F5, Qt::ShiftModifier);
        QVERIFY(window->property("presenting").toBool());
        QCOMPARE(d.selected(), 0);
        d.select(d.count() - 1);
        QTest::keyClick(window, Qt::Key_F5, Qt::ShiftModifier);
        QVERIFY(window->property("presenting").toBool());
        QCOMPARE(d.selected(), 0);
        QTest::keyClick(window, Qt::Key_Escape);
        QVERIFY(!window->property("presenting").toBool());
        auto presenterWindow = window->findChild<QQuickWindow *>("presenterWindow");
        QVERIFY(presenterWindow);
        window->setProperty("presenting", true);
        presenterWindow->show();
        presenterWindow->requestActivate();
        QTest::keyClick(presenterWindow, Qt::Key_Escape);
        QTRY_VERIFY(!window->property("presenting").toBool());
        QString trial2025 = QFINDTESTDATA("../trials/rails-world-2025/presentation.md");
        if (!trial2025.isEmpty()) {
            QVERIFY(d.loadPath(trial2025));
            for (int slide : {1, 60, 121}) {
                d.select(slide);
                QVERIFY(QMetaObject::invokeMethod(window, "openMarkdown"));
                QTest::qWait(100);
                QCOMPARE(source->property("text").toString(), d.source());
                QImage screenshot = window->grabWindow();
                auto sourceFlick = window->findChild<QQuickItem *>("sourceFlick");
                QVERIFY(sourceFlick);
                QRect area(sourceFlick->mapToScene(QPointF(40, 30)).toPoint(), QSize(700, 300));
                int textPixels = 0;
                for (int y = area.top(); y < area.bottom(); ++y)
                    for (int x = area.left(); x < area.right(); ++x) {
                        QColor pixel = screenshot.pixelColor(x, y);
                        if (pixel.red() > 120 && pixel.green() > 120 && pixel.blue() > 120)
                            ++textPixels;
                    }
                QVERIFY2(textPixels > 200,
                         "Scrolled Markdown viewport must draw source text, not a blank pane");
            }
        }
        d.editSource("# Short document\n");
        QVERIFY(QMetaObject::invokeMethod(window, "openMarkdown"));
        QTest::qWait(60);
        for (int i = 0; i < 3; ++i) {
            QTest::keyClick(window, Qt::Key_Return, Qt::ControlModifier);
            QTest::qWait(60);
            QCOMPARE(d.count(), i + 2);
            QCOMPARE(flick->property("contentY").toDouble(), 0.0);
            QVERIFY(flick->property("contentHeight").toDouble() <
                    flick->property("height").toDouble());
        }
        d.editSource(many);
        d.select(10);
        QVERIFY(QMetaObject::invokeMethod(window, "openMarkdown"));
        QTest::qWait(60);
        double middleY = flick->property("contentY").toDouble();
        QVERIFY(QMetaObject::invokeMethod(window, "addSlide"));
        QTest::qWait(60);
        QCOMPARE(flick->property("contentY").toDouble(), middleY);
        d.select(d.count() - 1);
        QVERIFY(QMetaObject::invokeMethod(window, "openMarkdown"));
        QTest::qWait(60);
        double bottomY = flick->property("contentY").toDouble();
        QVERIFY(QMetaObject::invokeMethod(window, "addSlide"));
        QTest::qWait(60);
        double addedScroll = flick->property("contentY").toDouble() - bottomY;
        QVERIFY(addedScroll >= 0 && addedScroll < 150);
        QVERIFY(QMetaObject::invokeMethod(source, "positionToRectangle", Q_RETURN_ARG(QRectF, rect),
                                          Q_ARG(int, d.sourcePosition())));
        double cursorBottom = rect.bottom() - flick->property("contentY").toDouble();
        QVERIFY(cursorBottom > 0 && cursorBottom <= flick->property("height").toDouble());

        // Adding a visible slide must preserve the sidebar viewport, including
        // when the model resets well below the start of a long presentation.
        window->setProperty("markdown", false);
        d.editSource(many);
        d.select(15);
        QTest::qWait(60);
        list->setProperty("contentY", list->property("originY").toDouble() + 12 * slideStep);
        QTest::qWait(60);
        const double sidebarY = list->property("contentY").toDouble() - list->property("originY").toDouble();
        QVERIFY(QMetaObject::invokeMethod(window, "addSlide"));
        QTest::qWait(100);
        QCOMPARE(d.selected(), 16);
        QCOMPARE(list->property("contentY").toDouble() - list->property("originY").toDouble(), sidebarY);

        // When insertion falls below the viewport, reveal only the overflow.
        const int lastVisible = int((sidebarY + list->height() - 108) / slideStep);
        d.select(lastVisible);
        QTest::qWait(60);
        const double beforeInsert = list->property("contentY").toDouble() - list->property("originY").toDouble();
        const double expected = qMax(beforeInsert, (lastVisible + 1) * slideStep + 108 - list->height());
        QVERIFY(QMetaObject::invokeMethod(window, "addSlide"));
        QTest::qWait(100);
        const double afterInsert = list->property("contentY").toDouble() - list->property("originY").toDouble();
        QVERIFY(qAbs(afterInsert - expected) < 1);
        QVERIFY(afterInsert - beforeInsert <= slideStep);
        // Map the live cursor through the padding omitted by the slide editor.
        QString cursorSlides;
        for (int i = 0; i < 10; ++i)
            cursorSlides += (i ? "\n\n---\n\n\n" : "\n\n") +
                            QString("# Slide %1\n\nfirst paragraph\nsecond word here").arg(i) +
                            QString("\nmore text").repeated(20);
        d.editSource("---\ntitle: Cursor\n---\n" + cursorSlides + "\n\n");
        d.select(7);
        auto bodyStart = [&] {
            return d.source().indexOf(QString("# Slide %1").arg(d.selected()));
        };
        editor->forceActiveFocus();
        int slideCursor = d.slideText().indexOf("word") + 2;
        editor->setProperty("cursorPosition", slideCursor);
        QTest::keyClick(window, Qt::Key_Period, Qt::ControlModifier);
        QVERIFY(source->hasActiveFocus());
        QCOMPARE(d.selected(), 7);
        QCOMPARE(source->property("cursorPosition").toInt(), bodyStart() + slideCursor);
        slideCursor = d.slideText().size() - 4;
        source->setProperty("cursorPosition", bodyStart() + slideCursor);
        QTest::keyClick(window, Qt::Key_X);
        ++slideCursor;
        QTest::keyClick(window, Qt::Key_Period, Qt::ControlModifier);
        QVERIFY(editor->hasActiveFocus());
        QCOMPARE(editor->property("cursorPosition").toInt(), slideCursor);
        auto slideFlick =
            window->findChild<QObject *>("slideScroll")->property("contentItem").value<QObject *>();
        QVERIFY(QMetaObject::invokeMethod(editor, "positionToRectangle", Q_RETURN_ARG(QRectF, rect),
                                          Q_ARG(int, slideCursor)));
        QTRY_VERIFY(rect.top() >= slideFlick->property("contentY").toDouble() &&
                    rect.bottom() <= slideFlick->property("contentY").toDouble() +
                                         slideFlick->property("height").toDouble());
        QTest::keyClick(window, Qt::Key_Y);
        ++slideCursor;
        auto modeButton = window->findChild<QQuickItem *>("modeButton");
        QVERIFY(modeButton);
        QTest::mouseClick(
            window, Qt::LeftButton, Qt::NoModifier,
            modeButton->mapToScene(QPointF(modeButton->width() / 2, modeButton->height() / 2))
                .toPoint());
        QVERIFY(source->hasActiveFocus());
        QCOMPARE(source->property("cursorPosition").toInt(), bodyStart() + slideCursor);

        QTest::keyClick(window, Qt::Key_Tab);
        for (int i = 0; i < 2; ++i) {
            QTest::keyClick(window, Qt::Key_Period, Qt::ControlModifier);
            QVERIFY(list->hasActiveFocus());
        }
        QTest::keyClick(window, Qt::Key_Tab);
        QCOMPARE(d.selected(), 7);
        QCOMPARE(source->property("cursorPosition").toInt(), bodyStart() + slideCursor);

        d.select(0);
        const int headerCursor = d.source().indexOf("Cursor") + 2;
        source->setProperty("cursorPosition", headerCursor);
        QTest::keyClick(window, Qt::Key_Period, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_Period, Qt::ControlModifier);
        QCOMPARE(source->property("cursorPosition").toInt(), headerCursor);

        // A sidebar slide change cancels the old position in either editor.
        for (auto activeEditor : {source, editor}) {
            activeEditor->setProperty("cursorPosition",
                                      activeEditor->property("cursorPosition").toInt() + 4);
            QTest::keyClick(window, Qt::Key_Tab);
            QTest::keyClick(window, Qt::Key_Right);
            QTest::keyClick(window, Qt::Key_Tab);
            QVERIFY(activeEditor->hasActiveFocus());
            QCOMPARE(activeEditor->property("cursorPosition").toInt(),
                     activeEditor == source ? bodyStart() : 0);
            QTest::keyClick(window, Qt::Key_Period, Qt::ControlModifier);
        }
        QCOMPARE(d.selected(), 2);

        // Tab preserves source-only positions and the current slide's cursor and viewport.
        d.editSource("---\ntitle: Test\n---\n\n" + many);
        d.select(20);
        QVERIFY(QMetaObject::invokeMethod(window, "openMarkdown"));
        const int metadataCursor = d.source().indexOf("Test") + 2;
        source->setProperty("cursorPosition", metadataCursor);
        QCOMPARE(d.selected(), 0);
        QTest::keyClick(window, Qt::Key_Tab);
        QVERIFY(list->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Tab);
        QVERIFY(source->hasActiveFocus());
        QCOMPARE(source->property("cursorPosition").toInt(), metadataCursor);
        const int retainedCursor = d.source().indexOf("# Slide 20") + 6;
        source->setProperty("cursorPosition", retainedCursor);
        QCOMPARE(d.selected(), 20);
        QTest::qWait(60);
        const double retainedScroll = flick->property("contentY").toDouble();
        QTest::keyClick(window, Qt::Key_Tab);
        QTest::keyClick(window, Qt::Key_Tab);
        QVERIFY(source->hasActiveFocus());
        QCOMPARE(source->property("cursorPosition").toInt(), retainedCursor);
        QTRY_COMPARE(flick->property("contentY").toDouble(), retainedScroll);
        QTest::keyClick(window, Qt::Key_Tab);
        QTest::keyClick(window, Qt::Key_Down);
        QCOMPARE(d.selected(), 21);
        QTest::keyClick(window, Qt::Key_Tab);
        QCOMPARE(source->property("cursorPosition").toInt(), int(d.source().indexOf("# Slide 21")));
        QTest::keyClick(window, Qt::Key_Tab);
        QVERIFY(list->hasActiveFocus());
        d.select(0);
        QTest::keyClick(window, Qt::Key_Tab);
        QCOMPARE(source->property("cursorPosition").toInt(), int(d.source().indexOf("# Slide 0")));

        d.editSource("---\ntitle: Test\n---\n\n" + many);
        d.select(d.count() - 1);
        QVERIFY(QMetaObject::invokeMethod(window, "openMarkdown"));
        QTRY_VERIFY(list->property("contentY").toDouble() > list->property("originY").toDouble());
        QTest::keyClick(window, Qt::Key_Home, Qt::ControlModifier);
        QCOMPARE(source->property("cursorPosition").toInt(), 0);
        QCOMPARE(d.selected(), 0);
        QTRY_VERIFY(
            qAbs(list->property("contentY").toDouble() - list->property("originY").toDouble()) < 1);
        QVERIFY(source->hasActiveFocus());

        d.editSource("---\ntitle: Test\n---\n\n# First\n\n---\n\n# Second\n");
        d.select(1);
        QVERIFY(QMetaObject::invokeMethod(window, "openMarkdown"));
        QTest::keyClick(window, Qt::Key_Up, Qt::ControlModifier);
        QCOMPARE(d.selected(), 0);
        QCOMPARE(source->property("cursorPosition").toInt(), d.sourcePosition() + 1);
        QTRY_VERIFY(dividerVisible()); // The closing frontmatter --- anchors slide one.
        QString tall = "---\ntitle: Test\n---\n\n# First\n\n---\n\n# Tall\n";
        for (int line = 0; line < 100; ++line)
            tall += QString("Line %1\n").arg(line);
        tall += "\n---\n\n# Last\n";
        d.editSource(tall);
        d.select(0);
        QVERIFY(QMetaObject::invokeMethod(window, "openMarkdown"));
        QTest::keyClick(window, Qt::Key_Down, Qt::ControlModifier);
        QCOMPARE(d.selected(), 1);
        int divider = d.source().lastIndexOf('\n', d.sourcePosition() - 2) + 1;
        QRectF startDivider;
        QVERIFY(QMetaObject::invokeMethod(source, "positionToRectangle",
                                          Q_RETURN_ARG(QRectF, startDivider),
                                          Q_ARG(int, divider + 1)));
        QTRY_VERIFY(qAbs(flick->property("contentY").toDouble() -
                         (startDivider.y() - source->property("topPadding").toDouble() - 2)) < 2);
        QTRY_VERIFY(dividerVisible());
        window->setProperty("allowClose", true);
        window->close();
    }
    void exportRejectsIncompleteSlideStructure() {
        QTemporaryDir tmp;
        Deck d;
        d.editSource("# One\n---\n# Two\n---\n# Three\n");
        d.select(1);
        d.editSlide("```rust\nfn main() {}");
        QCOMPARE(d.count(), 3);
        const QString output = tmp.filePath("existing.pdf");
        write(output, "keep me");
        QVERIFY(!d.exportPdf(output));
        QVERIFY(!d.exportPptx(tmp.filePath("out.pptx")));
        QVERIFY(!d.renderImages(tmp.filePath("rendered")));
        QSignalSpy finished(&d, &Deck::exportFinished);
        d.startExport("pdf", output);
        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.first().first().toBool());
        QVERIFY(d.exportStatus().contains("Unclosed code fence"));
        QFile file(output);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArray("keep me"));
        const auto snapshot = QJsonDocument(QJsonObject{{"source", d.source()}, {"path", tmp.filePath("p.md")}}).toJson();
        write(tmp.filePath("snapshot.json"), QString::fromUtf8(snapshot));
        Deck worker;
        QVERIFY(!worker.loadExportSnapshot(tmp.filePath("snapshot.json")));
        QCOMPARE(d.count(), 3);
        d.editSlide("```rust\nfn main() {}\n```");
        QVERIFY(d.exportPdf(tmp.filePath("complete.pdf")));
        QPdfDocument pdf;
        QCOMPARE(pdf.load(tmp.filePath("complete.pdf")), QPdfDocument::Error::None);
        QCOMPARE(pdf.pageCount(), 3);
    }
    void saveCopyRollsBackOnFailure() {
        QTemporaryDir tmp;
        const QString original = tmp.filePath("original"), destination = tmp.filePath("copy");
        QDir().mkpath(original + "/images");
        QDir().mkpath(destination + "/images");
        write(original + "/images/a.png", "first");
        write(original + "/images/z.png", "last");
        write(destination + "/images/z.png", "different");
        Deck d;
        QVERIFY(d.savePath(original + "/presentation.md"));
        QVERIFY(!d.saveCopyPath(destination + "/presentation.md"));
        QVERIFY(!QFile::exists(destination + "/images/a.png"));
        QFile::remove(destination + "/images/z.png");
        QDir().mkdir(destination + "/blocked.md");
        QVERIFY(!d.saveCopyPath(destination + "/blocked.md"));
        QVERIFY(!QFile::exists(destination + "/images/a.png"));
        QVERIFY(!QFile::exists(destination + "/images/z.png"));
        QCOMPARE(d.path(), original + "/presentation.md");
        QVERIFY(d.saveCopyPath(destination + "/presentation.md"));
        QVERIFY(QFile::exists(destination + "/images/a.png"));
        QCOMPARE(d.path(), destination + "/presentation.md");
    }
    void saveCopyCopiesNestedMedia() {
        QTemporaryDir tmp;
        const QString original = nestedMediaDeck(tmp);
        Deck d;
        QVERIFY(d.loadPath(original + "/talk.md"));
        QCOMPARE(d.count(), 4);
        for (int i = 0; i < 3; ++i)
            QVERIFY(slideProblems(d.slide(i), d.baseDir()).isEmpty());
        QCOMPARE(slideProblems(d.slide(3), d.baseDir()),
                 QStringList{"Missing media: images/gone.png"});
        const QString copy = tmp.filePath("copy");
        QVERIFY(QDir().mkpath(copy + "/images"));
        write(copy + "/images/.hype-poster-0123456789abcdef.jpg", "other cache");
        // Its own fonts, and a template kept beside it, go along with its pictures.
        QVERIFY(QDir().mkpath(original + "/fonts") &&
                QDir().mkpath(original + "/templates/studio"));
        write(original + "/fonts/Brand.ttf", "font");
        write(original + "/templates/studio/presentation.md", "# Studio\n");
        QVERIFY2(d.saveCopyPath(copy + "/talk.md"), qPrintable(d.status()));
        QCOMPARE(d.path(), copy + "/talk.md");
        QVERIFY(QFileInfo::exists(copy + "/fonts/Brand.ttf"));
        QVERIFY(QFileInfo::exists(copy + "/templates/studio/presentation.md"));
        for (const QString &relative :
             {QString("images/nested/photo.png"), QString("videos/clips/talk.mp4"),
              QString("images/posters/.cover.png"), QString("images/.private/logo.png"),
              QString("images/unused/extra.txt")}) {
            QFile a(original + '/' + relative), b(copy + '/' + relative);
            QVERIFY2(b.open(QIODevice::ReadOnly), qPrintable(relative));
            QVERIFY(a.open(QIODevice::ReadOnly));
            QCOMPARE(b.readAll(), a.readAll());
        }
        QFile cache(copy + "/images/.hype-poster-0123456789abcdef.jpg");
        QVERIFY(cache.open(QIODevice::ReadOnly));
        QCOMPARE(cache.readAll(), QByteArray("other cache"));
        for (int i = 0; i < 3; ++i)
            QVERIFY(slideProblems(d.slide(i), d.baseDir()).isEmpty());
        QCOMPARE(slideProblems(d.slide(3), d.baseDir()),
                 QStringList{"Missing media: images/gone.png"});
    }
    void saveCopyRemovesCreatedDirectories() {
        QTemporaryDir tmp;
        const QString original = nestedMediaDeck(tmp), blocked = tmp.filePath("blocked");
        Deck d;
        QVERIFY(d.loadPath(original + "/talk.md"));
        QVERIFY(QDir().mkpath(blocked + "/talk.md"));
        QVERIFY(!d.saveCopyPath(blocked + "/talk.md"));
        QVERIFY(!QFileInfo::exists(blocked + "/images"));
        QVERIFY(!QFileInfo::exists(blocked + "/videos"));
        QCOMPARE(d.path(), original + "/talk.md");
    }
    void saveCopyRejectsNestedCollision() {
        QTemporaryDir tmp;
        const QString original = nestedMediaDeck(tmp), clash = tmp.filePath("clash");
        Deck d;
        QVERIFY(d.loadPath(original + "/talk.md"));
        QVERIFY(QDir().mkpath(clash + "/images/nested"));
        write(clash + "/images/nested/photo.png", "different");
        QVERIFY(!d.saveCopyPath(clash + "/talk.md"));
        QVERIFY2(d.status().contains("images/nested/photo.png"), qPrintable(d.status()));
        QVERIFY(!QFileInfo::exists(clash + "/videos"));
        QVERIFY(!QFileInfo::exists(clash + "/images/posters"));
        QFile kept(clash + "/images/nested/photo.png");
        QVERIFY(kept.open(QIODevice::ReadOnly));
        QCOMPARE(kept.readAll(), QByteArray("different"));
    }
    void saveCopyRejectsBrokenReferences() {
        QTemporaryDir tmp;
        const QString escape = tmp.filePath("escape"), copy = tmp.filePath("deep/copy");
        QImage image(8, 8, QImage::Format_RGB32);
        image.fill(Qt::green);
        QVERIFY(image.save(tmp.filePath("outside.png")));
        QVERIFY(QDir().mkpath(escape + "/images"));
        QVERIFY(image.save(escape + "/images/kept.png"));
        write(escape + "/talk.md",
              "![](images/kept.png)\n\n---\n\n![](images/../../outside.png)\n");
        Deck d;
        QVERIFY(d.loadPath(escape + "/talk.md"));
        QCOMPARE(d.count(), 2);
        QVERIFY(slideProblems(d.slide(0), d.baseDir()).isEmpty());
        QVERIFY(slideProblems(d.slide(1), d.baseDir()).isEmpty());
        QVERIFY(QDir().mkpath(copy));
        QVERIFY(!d.saveCopyPath(copy + "/talk.md"));
        QVERIFY(!QFileInfo::exists(copy + "/talk.md"));
        QVERIFY(!QFileInfo::exists(copy + "/images"));
        QCOMPARE(d.path(), escape + "/talk.md");
        QVERIFY2(d.status().contains("slide 2"), qPrintable(d.status()));
        QVERIFY2(d.status().contains("Missing media"), qPrintable(d.status()));
    }
    void saveCopyIgnoresItsStagingDirectory() {
        QTemporaryDir tmp;
        const QString original = tmp.filePath("original"),
                      copy = tmp.filePath("original/videos/copy");
        QVERIFY(QDir().mkpath(original + "/images"));
        QVERIFY(QDir().mkpath(copy));
        write(original + "/images/extra.txt", "extra");
        write(original + "/talk.md", "# Hello");
        Deck d;
        QVERIFY(d.loadPath(original + "/talk.md"));
        QVERIFY(d.saveCopyPath(copy + "/talk.md"));
        QFile extra(copy + "/images/extra.txt");
        QVERIFY(extra.open(QIODevice::ReadOnly));
        QCOMPARE(extra.readAll(), QByteArray("extra"));
        for (QDirIterator it(copy, QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot,
                             QDirIterator::Subdirectories);
             it.hasNext();) {
            const QString entry = it.next();
            QVERIFY2(!entry.contains(".hype-save-"), qPrintable(entry));
        }
    }
    void mediaControlsPreserveCodeAndAltText() {
        Deck d;
        const QString examples = "```markdown\n![](fenced.png)\n```\n"
            "    ![](indented.png)\n\n`![](inline.png)`\n<!-- ![](comment.png) -->\n";
        d.editSlide(examples + "![fit alt=\"fit left right span loop\"](photo.png)");
        d.setMediaMode("span");
        QVERIFY(d.slideText().startsWith(examples));
        QVERIFY(d.slideText().endsWith("![span alt=\"fit left right span loop\"](photo.png)"));
        d.setMediaBackground("blur");
        QVERIFY(d.slideText().contains("alt=\"fit left right span loop\""));
        QVERIFY(d.slideText().startsWith(examples));
        d.editSlide("# Headline\n![span](photo.png)");
        d.setMediaBackground("white");
        QVERIFY(d.slideText().endsWith("![fit background=white](photo.png)"));
        QVERIFY(parseMedia(d.slideText(), {}).error.isEmpty());
        QVERIFY(!parseMedia(d.slideText(), {}).span);
        d.setMediaBackground("black");
        QVERIFY(d.slideText().endsWith("![fit background=black](photo.png)"));
        d.setMediaBackground("theme");
        QCOMPARE(parseMedia(d.slideText(), {}).background, QString("theme"));
        d.editSlide("![Sloop rigging](photo.png)");
        d.setMediaMode("fit");
        QVERIFY(!parseMedia(d.slideText(), {}).span);
        QVERIFY(parseMedia(d.slideText(), {}).error.isEmpty());
        QVERIFY(d.slideText().contains("alt=\"Sloop rigging\""));
        QVERIFY(!parseMedia("```sh\n# Comment\n```\n![](photo.png)", {}).span);
        QVERIFY(parseMedia("# Headline\n![](photo.png)", {}).span);
        const QString original = d.source();
        d.setMediaMode("invalid");
        QCOMPARE(d.source(), original);
    }
    void placementControls() {
        Deck d;
        d.editSlide("# Headline\n![span background=blur alt=\"Company\"](logo.png)");
        d.setMediaPosition("bottom-right");
        auto m = parseMedia(d.slideText(), {});
        QVERIFY2(m.error.isEmpty(), qPrintable(m.error));
        QCOMPARE(m.position, QString("bottom-right"));
        QCOMPARE(m.size, 10.0);
        QVERIFY(m.background.isEmpty());
        QVERIFY(d.slideText().contains("alt=\"Company\""));
        QCOMPARE(d.media()["position"].toString(), QString("bottom-right"));
        QCOMPARE(d.media()["size"].toDouble(), 10.0);
        QCOMPARE(d.media()["alignment"].toInt(), int(Qt::AlignRight | Qt::AlignBottom));
        QCOMPARE(d.property("mediaPositions").toStringList(), mediaPositions());
        d.setMediaSize(12.5);
        QCOMPARE(parseMedia(d.slideText(), {}).size, 12.5);
        d.setMediaSize(20);
        QCOMPARE(parseMedia(d.slideText(), {}).size, 20.0);
        d.setMediaPosition("top-left");
        m = parseMedia(d.slideText(), {});
        QCOMPARE(m.position, QString("top-left"));
        QCOMPARE(m.size, 20.0); // Moving keeps the chosen size.
        d.setMediaMode("fit");
        m = parseMedia(d.slideText(), {});
        QVERIFY(m.error.isEmpty());
        QVERIFY(!m.placed());
        const QString unplaced = d.source();
        d.setMediaSize(10); // Size only applies to placed images.
        QCOMPARE(d.source(), unplaced);
        d.setMediaPosition("nowhere");
        QCOMPARE(d.source(), unplaced);
        d.editSlide("![](demo.mp4)");
        const QString video = d.source();
        d.setMediaPosition("bottom-right");
        QCOMPARE(d.source(), video);
        // Choosing a background returns a placed image to a full layout.
        d.editSlide("![position=bottom-right size=20%](logo.png)");
        d.setMediaBackground("white");
        m = parseMedia(d.slideText(), {});
        QVERIFY2(m.error.isEmpty(), qPrintable(m.error));
        QVERIFY(!m.placed());
        QCOMPARE(m.background, QString("white"));
    }
    void placementUndoesStepByStep() {
        Deck d;
        d.editSource("# Headline\n\n![fit background=white alt=\"Logo\"](logo.png)\n");
        const QString original = d.source();
        d.setMediaPosition("bottom-right");
        const QString placed = d.source();
        d.setMediaSize(20);
        QCOMPARE(parseMedia(d.slideSource(), {}).size, 20.0);
        d.undo();
        QCOMPARE(d.source(), placed);
        d.undo();
        QCOMPARE(d.source(), original); // fit, background, and alt text all come back.
        d.redo();
        QCOMPARE(d.source(), placed);
    }
    void replacingPlacedMediaKeepsPlacement() {
        const QString placed =
            "# Headline\n\n![position=bottom-right size=20% alt=\"Old\"](old.png)\n";
        auto m = parseMedia(withReplacedMedia(placed, "new.png"), {});
        QCOMPARE(m.file, QString("new.png"));
        QCOMPARE(m.position, QString("bottom-right"));
        QCOMPARE(m.size, 20.0);
        QVERIFY(m.error.isEmpty());
        // Videos cannot be placed, and unplaced media is replaced as before.
        QVERIFY(!parseMedia(withReplacedMedia(placed, "demo.mp4"), {}).placed());
        QVERIFY(parseMedia(withReplacedMedia(placed, "demo.mp4"), {}).error.isEmpty());
        QCOMPARE(withReplacedMedia("# Headline\n![fit](old.png)", "new.png"),
                 QString("# Headline\n![](<new.png>)"));
        QCOMPARE(withReplacedMedia("# Headline", "new.png"),
                 QString("# Headline\n![](<new.png>)\n"));

        // Importing a file onto a placed slide keeps it in the corner.
        QTemporaryDir tmp;
        Deck deck;
        QVERIFY(deck.savePath(tmp.path() + "/talk.md"));
        QImage logo(40, 20, QImage::Format_RGB32);
        logo.fill(Qt::red);
        QVERIFY(logo.save(tmp.path() + "/new.png"));
        deck.editSlide(placed);
        QVERIFY(deck.importMedia(QUrl::fromLocalFile(tmp.path() + "/new.png")));
        m = parseMedia(deck.slideSource(), deck.baseDir());
        QCOMPARE(m.position, QString("bottom-right"));

        // Keep enough detail to enlarge the image after pasting it into a small box.
        deck.editSlide(placed);
        QImage large(4800, 3600, QImage::Format_RGB32);
        large.fill(Qt::blue);
        QApplication::clipboard()->setImage(large);
        QVERIFY(deck.pasteMedia());
        QTRY_VERIFY_WITH_TIMEOUT(!deck.compressingImage(), 10000);
        QVERIFY(deck.savePastedMedia("pasted").isEmpty());
        m = parseMedia(deck.slideSource(), deck.baseDir());
        QCOMPARE(m.position, QString("bottom-right"));
        QCOMPARE(m.size, 20.0);
        QCOMPARE(QImage(m.path).size(), QSize(2880, 2160));
        const QString pastedPath = m.path;
        deck.setMediaSize(35);
        deck.setMediaMode("fit");
        m = parseMedia(deck.slideSource(), deck.baseDir());
        QCOMPARE(m.path, pastedPath);
        QVERIFY(!m.placed());
        QCOMPARE(QImage(m.path).size(), QSize(2880, 2160));
    }
    void mediaImportCollisionAndPortability() {
        QTemporaryDir tmp;
        QDir().mkdir(tmp.path() + "/deck");
        QDir().mkdir(tmp.path() + "/source");
        Deck d;
        QVERIFY(d.savePath(tmp.path() + "/deck/presentation.md"));
        QImage a(10, 10, QImage::Format_RGB32);
        a.fill(Qt::red);
        a.save(tmp.path() + "/source/photo.png");
        d.importMedia(QUrl::fromLocalFile(tmp.path() + "/source/photo.png"));
        d.importMedia(QUrl::fromLocalFile(tmp.path() + "/source/photo.png"));
        QCOMPARE(QDir(tmp.path() + "/deck/images").entryList(QDir::Files).size(), 1);
        a.fill(Qt::blue);
        a.save(tmp.path() + "/source/photo.png");
        d.importMedia(QUrl::fromLocalFile(tmp.path() + "/source/photo.png"));
        QCOMPARE(QDir(tmp.path() + "/deck/images").entryList(QDir::Files).size(), 2);
        QVERIFY(d.source().contains("photo-2.png"));
        QVERIFY(slideProblems(d.slideSource(), d.baseDir()).isEmpty());
        QCOMPARE(d.slideSource().count("![]("), 1);
        QVERIFY(d.importMedia(QUrl::fromLocalFile(tmp.path() + "/source/photo.png"), true));
        QCOMPARE(d.count(), 2);
        for (int i = 0; i < d.count(); ++i) QVERIFY(slideProblems(d.slide(i), d.baseDir()).isEmpty());
        write(tmp.path() + "/source/invalid.png", "not an image");
        QVERIFY(!d.importMedia(QUrl::fromLocalFile(tmp.path() + "/source/invalid.png"), true));
        QCOMPARE(d.count(), 2);
    }
    void navigationKeepsDocumentControlsStable() {
        if (qEnvironmentVariable("HYPE_GUI_TESTS") == "0")
            QSKIP("HYPE_GUI_TESTS=0 skips the window-level tests");
        QQuickStyle::setStyle("Basic");
        qmlRegisterType<SlideItem>("Hype", 1, 0, "SlideCanvas");
        qmlRegisterType<AppTheme>("Hype", 1, 0, "AppTheme");
        Deck d;
        d.editSource("# One\n\n---\n\n# Two\n\n---\n\n# Three\n");
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("deck", &d);
        engine.addImageProvider("slides", new Thumbnails(&d));
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        auto fonts = window->findChild<QObject *>("fontPicker");
        auto source = window->findChild<QQuickItem *>("sourceEditor");
        auto slide = window->findChild<QQuickItem *>("slideEditor");
        QVERIFY(fonts && source && slide);
        QTest::qWait(100);
        QSignalSpy fontListChanges(fonts, SIGNAL(visibleFontsChanged()));
        QSignalSpy sourceChanges(source, SIGNAL(textChanged()));
        QSignalSpy documentChanges(&d, &Deck::changed);
        QVERIFY(fontListChanges.isValid() && sourceChanges.isValid());
        const QString original = d.source();
        const int revision = d.revision();
        d.select(1);
        QCOMPARE(slide->property("text").toString(), d.slideText());
        d.extendSelection(2);
        QCOMPARE(d.selectionCount(), 2);
        QCOMPARE(d.revision(), revision);
        QCOMPARE(d.source(), original);
        QCOMPARE(documentChanges.count(), 0);
        QCOMPARE(fontListChanges.count(), 0);
        QCOMPARE(sourceChanges.count(), 0);
        // Content changes must still synchronize both editors, without rebuilding
        // the font picker on every typed character.
        d.select(1);
        d.editSlide("# Edited");
        QCOMPARE(source->property("text").toString(), d.source());
        QCOMPARE(slide->property("text").toString(), d.slideText());
        QVERIFY(sourceChanges.count() > 0);
        QCOMPARE(fontListChanges.count(), 0);
        d.undo();
        QCOMPARE(source->property("text").toString(), original);
        d.redo();
        QCOMPARE(slide->property("text").toString(), QString("# Edited"));
        QString family = d.fontNames().first();
        if (family == d.fontName()) family = d.fontNames().last();
        d.chooseFont(family);
        QCOMPARE(fonts->property("displayText").toString(), family);
        QVERIFY(fontListChanges.count() > 0);
        // Saving only changes path/dirty state; those bindings must also refresh.
        QTemporaryDir tmp;
        QVERIFY(d.savePath(tmp.filePath("navigation.md")));
        QVERIFY(!window->title().contains(QString::fromUtf8(" •")));
        QCOMPARE(source->property("text").toString(), d.source());
        QVERIFY(QMetaObject::invokeMethod(window, "openMarkdown"));
        QTest::qWait(50);
        source->setProperty("cursorPosition", d.source().size());
        QCOMPARE(d.selected(), 2);
        QVERIFY(QMetaObject::invokeMethod(window, "setMode", Q_ARG(QVariant, "visual")));
        QCOMPARE(slide->property("text").toString(), d.slideText());
    }
    void documentChangesNotifySelectionAfterDocument() {
        Deck d;
        QStringList order;
        connect(&d, &Deck::changed, [&] { order << "changed"; });
        connect(&d, &Deck::selectionChanged, [&] { order << "selection"; });
        QSignalSpy fontChanges(&d, &Deck::fontChanged);
        d.editSource("# One\n\n---\n\n# Two\n");
        QCOMPARE(order, QStringList({"changed", "selection"}));
        order.clear();
        // Identical text only moves the selection.
        d.editSource(d.source());
        QCOMPARE(order, QStringList({"selection"}));
        // Edits that keep the font do not notify the font picker.
        const int fonts = fontChanges.count();
        d.editSource(d.source() + "\nMore");
        QCOMPARE(fontChanges.count(), fonts);
    }
    void replacedMediaRefreshesThumbnails() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("images"));
        const QString image = dir.filePath("images/photo.png");
        auto write = [&](QColor color, int size) {
            QImage picture(size, size, QImage::Format_RGB32);
            picture.fill(color);
            QVERIFY(picture.save(image));
        };
        write(Qt::red, 40);
        const QString path = dir.filePath("presentation.md");
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("# One\n\n---\n\n![](photo.png)\n");
        file.close();
        Deck d;
        QVERIFY(d.loadPath(path));
        const QString before = d.renderId(1);
        const qint64 bytes = d.totalBytes();
        const int revision = d.revision();
        QSignalSpy changes(&d, &Deck::changed);
        write(Qt::blue, 80);
        QTRY_VERIFY(changes.count() > 0);
        QVERIFY(d.revision() > revision);
        QVERIFY(d.renderId(1) != before);
        QVERIFY(d.totalBytes() != bytes);
        QCOMPARE(d.dirty(), false);
    }
    void replacedTemplatePicturesRefreshPlainSlides() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("kit/images/cases") && QDir(dir.path()).mkpath("talk"));
        auto picture = [&](const QString &file, QColor color, int size) {
            QImage image(size, size, QImage::Format_RGB32);
            image.fill(color);
            QVERIFY(image.save(dir.filePath(file)));
        };
        picture("kit/images/photo.png", Qt::red, 40);
        picture("kit/images/cases/logo.png", Qt::red, 40);
        write(dir.filePath("kit/presentation.md"), "# The kit\n");
        write(dir.filePath("talk/presentation.md"),
              "---\ntemplate: \"../kit/presentation.md\"\n---\n\n![](photo.png)\n\n---\n\n"
              "![](cases/logo.png)\n");
        Deck d;
        QVERIFY(d.loadPath(dir.filePath("talk/presentation.md")));
        QCOMPARE(slideProblems(d.slide(1), d.baseDir(), d.slidePalette(1)), QStringList());
        // A picture the slide takes from its template, changed there, redraws the slide.
        QString before = d.renderId(0);
        QSignalSpy changes(&d, &Deck::changed);
        picture("kit/images/photo.png", Qt::blue, 80);
        QTRY_VERIFY(changes.count() > 0);
        QVERIFY(d.renderId(0) != before);
        // So does one kept deeper in the template's folders.
        before = d.renderId(1);
        changes.clear();
        picture("kit/images/cases/logo.png", Qt::blue, 80);
        QTRY_VERIFY(changes.count() > 0);
        QVERIFY(d.renderId(1) != before);
        // And one a slide comes to name only later, once the typing has paused.
        picture("kit/images/cases/late.png", Qt::red, 40);
        d.select(1);
        d.editSlide("![](cases/late.png)\n");
        QTest::qWait(1700); // The watches catch up; render ids are reused for a second.
        before = d.renderId(1);
        changes.clear();
        picture("kit/images/cases/late.png", Qt::blue, 80);
        QTRY_VERIFY(changes.count() > 0);
        QVERIFY(d.renderId(1) != before);
        picture("kit/images/cases/component.png", Qt::red, 40);
        d.editSlide("<Image src=\"cases/component.png\"/>\n");
        QTest::qWait(1700);
        before = d.renderId(1);
        changes.clear();
        picture("kit/images/cases/component.png", Qt::blue, 80);
        QTRY_VERIFY(changes.count() > 0);
        QVERIFY(d.renderId(1) != before);
    }
    void fontSelection() {
        Deck d;
        QVERIFY(!d.fontNames().isEmpty());
        const QString original = d.source();
        QString family = d.fontNames().first();
        if (family == d.fontName())
            family = d.fontNames().last();
        d.chooseFont(family);
        QCOMPARE(d.fontName(), family);
        QCOMPARE(d.palette()["font"].toString(), family);
        QString changed = d.source();
        d.chooseFont("No such installed font");
        QCOMPARE(d.source(), changed);
        QTemporaryDir tmp;
        QVERIFY(d.savePath(tmp.path() + "/font.md"));
        Deck reopened;
        QVERIFY(reopened.loadPath(tmp.path() + "/font.md"));
        QCOMPARE(reopened.fontName(), family);
        d.undo();
        QCOMPARE(d.source(), original);
    }
    void themeSnapshot() {
        Deck d;
        if (!d.themeNames().contains("tokyo-night"))
            QSKIP("Tokyo Night is not installed");
        d.chooseTheme("tokyo-night");
        QVERIFY(d.source().contains("color_background:"));
        QCOMPARE(d.background(), QColor("#1a1b26"));
        QString before = d.source();
        d.chooseTheme("nord");
        d.undo();
        QCOMPARE(d.source(), before);
    }
    void shutdownDrainsAndRejectsRenders() {
        Deck deck;
        QStringList slides;
        for (int i = 0; i < 80; ++i)
            slides << QString("# Shutdown %1\n").arg(i) + QString("A long line to lay out.\n").repeated(200);
        deck.editSource(slides.join("\n---\n"));
        Thumbnails provider(&deck);
        std::vector<std::unique_ptr<QQuickImageResponse>> responses;
        for (int i = 0; i < deck.count(); ++i)
            responses.emplace_back(provider.requestImageResponse(deck.renderId(i),
                i % 2 ? QSize(340, 192) : QSize(1920, 1080)));
        QSignalSpy tailFinished(responses.back().get(), &QQuickImageResponse::finished);
        provider.shutdown();
        QCOMPARE(tailFinished.count(), 1);
        // The queued tail completes without running a render. Every running
        // response has finished before shutdown returns, while Qt is alive.
        std::unique_ptr<QQuickTextureFactory> tail(responses.back()->textureFactory());
        QVERIFY(!tail || tail->textureSize().isEmpty());
        QVERIFY(provider.requestImage(deck.renderId(0), nullptr, QSize(1920, 1080)).isNull());
        std::unique_ptr<QQuickImageResponse> late(provider.requestImageResponse(deck.renderId(0), QSize(340, 192)));
        std::unique_ptr<QQuickTextureFactory> lateTexture(late->textureFactory());
        QVERIFY(!lateTexture || lateTexture->textureSize().isEmpty());
        provider.shutdown(); // Idempotent for aboutToQuit, scope guard, and destructor.
    }
    void benchmarkNavigation() {
        if (!qEnvironmentVariableIsSet("HYPE_NAV_BENCHMARK"))
            QSKIP("Set HYPE_NAV_BENCHMARK=1 to measure keyboard slide navigation");
        QQuickStyle::setStyle("Basic");
        qmlRegisterType<SlideItem>("Hype", 1, 0, "SlideCanvas");
        qmlRegisterType<AppTheme>("Hype", 1, 0, "AppTheme");
        Deck d;
        QString path = qEnvironmentVariable("HYPE_NAV_DECK");
        if (path.isEmpty()) path = QFINDTESTDATA("fixtures/navigation.md");
        QVERIFY(d.loadPath(path, false));
        const auto parsed = parseDeck(d.source());
        QVERIFY(d.count() >= 3);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("deck", &d);
        engine.addImageProvider("slides", new Thumbnails(&d));
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        window->resize(1280, 800);
        auto source = window->findChild<QQuickItem *>("sourceEditor");
        auto list = window->findChild<QQuickItem *>("thumbnails");
        QVERIFY(source && list);
        const QString original = d.source();
        auto report = [](const QString &scenario, const QString &metric, QList<double> values) {
            std::sort(values.begin(), values.end());
            double total = 0;
            int slow = 0;
            for (double v : values) { total += v; slow += v > 16.67; }
            qInfo().noquote() << QString("NAV %1 %2 n=%3 median=%4 p95=%5 max=%6 mean=%7 over16ms=%8")
                .arg(scenario, metric).arg(values.size())
                .arg(values[values.size()/2], 0, 'f', 3)
                .arg(values[qMin(values.size()-1, qsizetype(values.size()*0.95))], 0, 'f', 3)
                .arg(values.last(), 0, 'f', 3).arg(total/values.size(), 0, 'f', 3).arg(slow);
        };
        const QString only = qEnvironmentVariable("HYPE_NAV_SCENARIO");
        for (const QString &scenario : {QString("markdown-cursor"), QString("markdown-sidebar"), QString("visual-sidebar")}) {
            if (!only.isEmpty() && only != scenario) continue;
            const bool markdown = scenario.startsWith("markdown");
            const bool cursor = scenario.endsWith("cursor");
            QVERIFY(QMetaObject::invokeMethod(window, "setMode", Q_ARG(QVariant, markdown ? "markdown" : "visual")));
            if (cursor) source->forceActiveFocus(); else list->forceActiveFocus();
            d.select(0);
            QTest::qWait(300);
            QList<double> dispatch, frame;
            // Both directions; enough time between keys for the prefetch timer and
            // one-second metadata caches to run, like held/repeated arrow keys.
            for (int direction : {1, -1}) {
                const int limit = qMin(d.count()-1, 60);
                for (int step = 0; step < limit; ++step) {
                    const int from = direction > 0 ? step : limit-step;
                    const int to = from + direction;
                    d.select(from);
                    if (cursor) {
                        // Cross a real separator with one native Up/Down event.
                        const int boundary = parsed.slides[qMax(from, to)].start;
                        const int position = direction > 0 ? original.lastIndexOf('\n', boundary-2)+1 : boundary;
                        source->setProperty("cursorPosition", position);
                        QCOMPARE(d.selected(), from);
                    }
                    QTest::qWait(70);
                    QEventLoop loop;
                    QTimer timeout;
                    timeout.setSingleShot(true);
                    bool painted = false;
                    const auto connection = connect(window, &QQuickWindow::frameSwapped, &loop, [&] {
                        painted = true;
                        loop.quit();
                    }, Qt::QueuedConnection);
                    connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
                    QElapsedTimer timer;
                    timer.start();
                    QTest::keyClick(window, direction > 0 ? Qt::Key_Down : Qt::Key_Up);
                    dispatch.append(timer.nsecsElapsed()/1e6);
                    QCOMPARE(d.selected(), to);
                    window->update();
                    timeout.start(2000);
                    loop.exec();
                    frame.append(timer.nsecsElapsed()/1e6);
                    disconnect(connection);
                    QVERIFY2(painted, "No frame was presented within two seconds");
                }
            }
            report(scenario, "key-ms", dispatch);
            report(scenario, "frame-ms", frame);
            QCOMPARE(d.source(), original);
        }
    }

    void navigationLatency() {
        if (!qEnvironmentVariableIsSet("HYPE_BENCHMARK"))
            QSKIP("Set HYPE_BENCHMARK=1 for navigation timings");
        QQuickStyle::setStyle("Basic");
        qmlRegisterType<SlideItem>("Hype", 1, 0, "SlideCanvas");
        qmlRegisterType<AppTheme>("Hype", 1, 0, "AppTheme");
        Deck d;
        QString path = qEnvironmentVariable("HYPE_BENCHMARK_DECK", QFINDTESTDATA("../trials/rails-world-2025/presentation.md"));
        QVERIFY(d.loadPath(path));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("deck", &d);
        engine.addImageProvider("slides", new Thumbnails(&d));
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto window = qobject_cast<QQuickWindow *>(engine.rootObjects()[0]);
        auto preview = window->findChild<QQuickItem *>("slidePreview");
        auto quick = window->findChild<QQuickItem *>("slideQuickPreview");
        QVERIFY(window && preview && quick);
        QTest::qWait(1500);
        // Walk forward at a reading pace, then at a held-key pace; report how long the
        // GUI thread is blocked by a selection and how long until the stage shows it.
        // A heartbeat exposes GUI-thread stalls that land between selections, such as the
        // deferred prefetch scan.
        QVector<qint64> gaps;
        QElapsedTimer beat;
        QTimer heart;
        heart.setInterval(2);
        connect(&heart, &QTimer::timeout, &heart, [&] { gaps.append(beat.restart()); });
        for (int pause : {400, 30}) {
            QVector<qint64> blocked, shown, first;
            gaps.clear();
            beat.start();
            heart.start();
            const int last = qMin(d.count() - 1, 60);
            d.select(0);
            QTest::qWait(1500);
            for (int i = 1; i <= last; ++i) {
                QElapsedTimer timer;
                timer.start();
                d.select(i);
                QCoreApplication::processEvents();
                blocked.append(timer.elapsed());
                const QString expected = "image://slides/" + d.renderId(i);
                qint64 firstShown = -1;
                while (timer.elapsed() < 3000) {
                    const bool sharp = preview->property("status").toInt() == 1 &&
                                       preview->property("source").toString().startsWith(expected);
                    if (firstShown < 0 && (sharp || quick->isVisible()))
                        firstShown = timer.elapsed();
                    if (sharp)
                        break;
                    QTest::qWait(1);
                }
                first.append(firstShown < 0 ? timer.elapsed() : firstShown);
                shown.append(timer.elapsed());
                QTest::qWait(pause);
            }
            auto describe = [](QVector<qint64> values) {
                std::sort(values.begin(), values.end());
                qint64 total = 0;
                for (auto v : values) total += v;
                return QString("mean %1 ms, p90 %2 ms, max %3 ms").arg(total / values.size())
                    .arg(values[values.size() * 9 / 10]).arg(values.last());
            };
            qInfo().noquote() << "Pause" << pause << "ms  blocked:" << describe(blocked);
            qInfo().noquote() << "Pause" << pause << "ms  first:  " << describe(first);
            qInfo().noquote() << "Pause" << pause << "ms  sharp:  " << describe(shown);
            heart.stop();
            qInfo().noquote() << "Pause" << pause << "ms  stalls: " << describe(gaps);
        }
        window->setProperty("allowClose", true);
        window->close();
    }
    void trialRenderingPerformance() {
        if (!qEnvironmentVariableIsSet("HYPE_BENCHMARK"))
            QSKIP("Set HYPE_BENCHMARK=1 for trial rendering timings");
        Deck d;
        QString path = qEnvironmentVariable("HYPE_BENCHMARK_DECK", QFINDTESTDATA("../trials/rails-world-2025/presentation.md"));
        QVERIFY(d.loadPath(path));
        Thumbnails provider(&d);
        QVector<QString> ids;
        for (int i = 0; i < d.count(); ++i)
            ids.append(d.renderId(i));
        for (int pass = 0; pass < 2; ++pass) {
            QElapsedTimer timer;
            timer.start();
            for (const QString &id : ids) {
                QSize size;
                QVERIFY(!provider.requestImage(id, &size, QSize(340, 192)).isNull());
            }
            qInfo() << (pass ? "Cached" : "Cold") << ids.size()
                    << "trial thumbnails:" << timer.elapsed() << "ms";
        }
        for (int pass = 0; pass < 2; ++pass) {
            QElapsedTimer timer;
            timer.start();
            for (const QString &id : ids.mid(0, 10))
                QVERIFY(!provider.requestImage(id, nullptr, QSize(1920, 1080)).isNull());
            qInfo() << (pass ? "Cached" : "Cold") << "first ten full previews:" << timer.elapsed() << "ms";
        }
        // Cold full-size cost per slide, slowest first: what a jump to an unprefetched slide pays.
        QVector<QPair<qint64, int>> costs;
        for (int i = 10; i < d.count(); ++i) {
            QElapsedTimer timer;
            timer.start();
            provider.requestImage(ids[i], nullptr, QSize(1920, 1080));
            costs.append({timer.elapsed(), i});
        }
        std::sort(costs.begin(), costs.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
        qint64 total = 0;
        for (const auto &cost : costs) total += cost.first;
        qInfo() << "Cold full previews for the rest:" << total << "ms, mean" << (costs.isEmpty() ? 0 : total / costs.size()) << "ms";
        for (const auto &cost : costs.mid(0, 8)) {
            const auto media = parseMedia(d.slide(cost.second), d.baseDir());
            qInfo().noquote() << QString("  slide %1: %2 ms  %3 %4 %5%6").arg(cost.second + 1).arg(cost.first)
                .arg(media.file, QImageReader(media.path).size().isValid() ? QString("%1x%2").arg(QImageReader(media.path).size().width()).arg(QImageReader(media.path).size().height()) : QString("-"),
                     media.span ? "span" : "fit", media.text.trimmed().isEmpty() ? "" : " +text");
        }
        int nextImage = 10;
        while (nextImage < d.count()) {
            const auto media = parseMedia(d.slide(nextImage), d.baseDir());
            if (!media.file.isEmpty() && !media.video) break;
            ++nextImage;
        }
        QVERIFY(nextImage < d.count());
        d.select(nextImage - 1);
        QTest::qWait(750);
        QElapsedTimer warmed;
        warmed.start();
        QVERIFY(!provider.requestImage(d.renderId(nextImage), nullptr, QSize(1920, 1080)).isNull());
        qInfo() << "Prefetched next full preview:" << warmed.nsecsElapsed() / 1000 << "microseconds";
    }
    void previewCacheSharedAcrossWorkers() {
        Deck deck;
        deck.editSource("# Shared preview cache");
        Thumbnails provider(&deck);
        const auto id = deck.renderId(0);
        const auto first = provider.requestImage(id, nullptr, QSize(340, 192));
        auto future = QtConcurrent::run([&] { return provider.requestImage(id, nullptr, QSize(340, 192)); });
        future.waitForFinished();
        QCOMPARE(future.result().cacheKey(), first.cacheKey());
        deck.editSource("# Updated preview cache");
        const auto updated = provider.requestImage(deck.renderId(0), nullptr, QSize(340, 192));
        QVERIFY(updated != first);
        // Larger rendering should retain the cached sidebar image.
        QVERIFY(!provider.requestImage(id, nullptr, QSize(1920, 1080)).isNull());
        QCOMPARE(provider.requestImage(id, nullptr, QSize(340, 192)).cacheKey(), first.cacheKey());
    }
    void rapidImageNavigation() {
        if (qEnvironmentVariable("HYPE_GUI_TESTS") == "0")
            QSKIP("HYPE_GUI_TESTS=0 skips the window-level tests");
        QTemporaryDir tmp;
        QVERIFY(QDir().mkpath(tmp.path() + "/images"));
        QString source;
        for (int i = 0; i < 18; ++i) {
            QImage image(1920, 1080, QImage::Format_RGB32);
            image.fill(QColor::fromHsv(i * 19, 230, 210));
            QVERIFY(image.save(QString("%1/images/%2.png").arg(tmp.path()).arg(i)));
            if (i) source += "\n---\n";
            source += QString("![span](%1.png)").arg(i);
        }
        write(tmp.path() + "/talk.md", source);
        Deck deck;
        QVERIFY(deck.loadPath(tmp.path() + "/talk.md"));
        QQuickStyle::setStyle("Basic");
        qmlRegisterType<SlideItem>("Hype", 1, 0, "SlideCanvas");
        qmlRegisterType<AppTheme>("Hype", 1, 0, "AppTheme");
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("deck", &deck);
        engine.addImageProvider("slides", new Thumbnails(&deck));
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto window = qobject_cast<QQuickWindow *>(engine.rootObjects()[0]);
        auto preview = window->findChild<QQuickItem *>("slidePreview");
        auto quick = window->findChild<QQuickItem *>("slideQuickPreview");
        auto frame = window->findChild<QQuickItem *>("slideFrame");
        QVERIFY(preview && quick && frame);
        for (int i = 0; i < 40; ++i) {
            deck.select((i * 7) % 18);
            QTest::qWait(5);
        }
        deck.select(17);
        QTRY_COMPARE_WITH_TIMEOUT(preview->property("status").toInt(), 1, 5000);
        auto capture = preview->grabToImage();
        QTRY_VERIFY(!capture->image().isNull());
        QCOMPARE(capture->image().pixelColor(capture->image().width() / 2, capture->image().height() / 2),
                 QColor::fromRgb(QColor::fromHsv(17 * 19, 230, 210).rgb()));
        // Let any earlier requests finish: they must not replace the chosen slide.
        QTest::qWait(250);
        capture = preview->grabToImage();
        QTRY_VERIFY(!capture->image().isNull());
        QCOMPARE(capture->image().pixelColor(capture->image().width() / 2, capture->image().height() / 2),
                 QColor::fromRgb(QColor::fromHsv(17 * 19, 230, 210).rgb()));
        // A late thumbnail must never cover the full render, even if its visible
        // state lags behind the full image's Ready notification.
        quick->setProperty("source", "image://slides/" + deck.renderId(0));
        QTRY_COMPARE_WITH_TIMEOUT(quick->property("status").toInt(), 1, 5000);
        quick->setVisible(true);
        QVERIFY(quick->isVisible());
        auto thumbnailCapture = quick->grabToImage();
        QTRY_VERIFY(!thumbnailCapture->image().isNull());
        QCOMPARE(thumbnailCapture->image().pixelColor(thumbnailCapture->image().width() / 2,
                                                      thumbnailCapture->image().height() / 2),
                 QColor::fromRgb(QColor::fromHsv(0, 230, 210).rgb()));
        auto stageCapture = frame->grabToImage();
        QTRY_VERIFY(!stageCapture->image().isNull());
        QCOMPARE(stageCapture->image().pixelColor(stageCapture->image().width() / 2,
                                                  stageCapture->image().height() / 2),
                 QColor::fromRgb(QColor::fromHsv(17 * 19, 230, 210).rgb()));
    }
    void imageTextOverlaysEveryLayout() {
        QTemporaryDir tmp;
        QVERIFY(QDir().mkpath(tmp.path() + "/images"));
        QImage portrait(80, 160, QImage::Format_RGB32);
        portrait.fill(Qt::blue);
        QVERIFY(portrait.save(tmp.path() + "/images/portrait.png"));
        Deck deck;
        QVERIFY(deck.savePath(tmp.path() + "/talk.md"));
        Thumbnails provider(&deck);
        for (const QString &layout : {QString("fit"), QString("background=blur"),
                                     QString("fit background=auto")}) {
            const QString mediaSource = "![" + layout + "](portrait.png)";
            deck.editSlide(mediaSource + "\n\n# Headline");
            const auto media = parseMedia(deck.slideSource(), deck.baseDir());
            QVERIFY(!media.span);
            QCOMPARE(media.overlay, 0.25);
            QCOMPARE(mediaRect(media), mediaRect(parseMedia(mediaSource, deck.baseDir())));
            const auto rendered = provider.requestImage(deck.renderId(0), nullptr, QSize(320, 180));
            int top = 180, bottom = 0;
            for (int y = 0; y < rendered.height(); ++y)
                for (int x = 0; x < rendered.width(); ++x) {
                    const auto color = rendered.pixelColor(x, y);
                    if (color.red() > 220 && color.green() > 220 && color.blue() > 220) {
                        top = qMin(top, y);
                        bottom = qMax(bottom, y);
                    }
                }
            QVERIFY(top > 50 && top < bottom && bottom < 130); // Centered over the picture.
            const auto overlay = provider.requestImage(deck.renderId(0) + "/overlay", nullptr, QSize(320, 180));
            QCOMPARE(overlay.pixelColor(0, 0).alpha(), 64);
        }
        deck.editSlide("![background=blur](portrait.png)\n\n# Headline");
        QVERIFY(deck.exportPdf(tmp.path() + "/talk.pdf"));
        QPdfDocument pdf;
        QCOMPARE(pdf.load(tmp.path() + "/talk.pdf"), QPdfDocument::Error::None);
        const auto page = pdf.render(0, QSize(320, 180));
        const auto background = page.pixelColor(0, 0);
        QCOMPARE(background.red(), 0);
        QCOMPARE(background.green(), 0);
        QVERIFY(qAbs(background.blue() - 191) <= 1); // PDF transparency rounding.
        deck.editSlide("![fit overlay=0](portrait.png)\n\n# Headline");
        QCOMPARE(parseMedia(deck.slideSource(), deck.baseDir()).overlay, 0.0);
    }
    void picturesSoftenOnlyBehindText() {
        QTemporaryDir tmp;
        QVERIFY(QDir().mkpath(tmp.path() + "/images"));
        QImage picture(1920, 1080, QImage::Format_RGB32);
        picture.fill(Qt::black);
        {
            QPainter painter(&picture);
            painter.fillRect(960, 0, 960, 1080, Qt::white);
        }
        const QString path = tmp.path() + "/images/picture.png";
        QVERIFY(picture.save(path));
        Deck deck;
        QVERIFY(deck.savePath(tmp.path() + "/talk.md"));
        Thumbnails provider(&deck);
        for (const QString &layout : {QString("span"), QString("fit"), QString("fit background=blur")}) {
            const QString source = "![" + layout + " overlay=0](picture.png)";
            deck.editSlide(source);
            const auto sharp = provider.requestImage(deck.renderId(0), nullptr, QSize(1920, 1080));
            QVERIFY(sharp.pixelColor(958, 300).red() < 5);
            deck.editSlide(source + "\n# A sharp headline");
            const auto soft = provider.requestImage(deck.renderId(0), nullptr, QSize(1920, 1080));
            const int edge = soft.pixelColor(958, 300).red();
            QVERIFY(edge > 10 && edge < 240); // Only a narrow transition at the picture's edge.
            QCOMPARE(soft.pixelColor(940, 300), QColor(Qt::black));
            QCOMPARE(soft.pixelColor(980, 300), QColor(Qt::white));
        }
        QVERIFY(deck.exportPdf(tmp.path() + "/talk.pdf"));
        QPdfDocument pdf;
        QCOMPARE(pdf.load(tmp.path() + "/talk.pdf"), QPdfDocument::Error::None);
        const auto exported = pdf.render(0, QSize(3840, 2160));
        const int edge = exported.pixelColor(1916, 600).red();
        QVERIFY(edge > 10 && edge < 240);
        QCOMPARE(QImage(path), picture); // Rendering never changes the source asset.
        const auto cached = softenedImage(picture, picture.size());
        const auto reused = QtConcurrent::run([&] { return softenedImage(picture, picture.size()); }).result();
        QCOMPARE(cached.cacheKey(), reused.cacheKey());
    }
    void blurredImageBackground() {
        QTemporaryDir tmp;
        QVERIFY(QDir().mkpath(tmp.path() + "/images"));
        QImage portrait(80, 160, QImage::Format_ARGB32_Premultiplied);
        portrait.fill(Qt::red);
        {
            QPainter painter(&portrait);
            painter.fillRect(0, 80, 80, 80, Qt::blue);
        }
        QVERIFY(portrait.save(tmp.path() + "/images/portrait.png"));
        write(tmp.path() + "/talk.md", "![fit background=theme](portrait.png)\n");
        Deck deck;
        QVERIFY(deck.loadPath(tmp.path() + "/talk.md"));
        const QString original = deck.source();
        deck.setMediaBackground("blur");
        const auto media = parseMedia(deck.slideSource(), deck.baseDir());
        QVERIFY(media.error.isEmpty());
        QCOMPARE(media.background, QString("blur"));
        QVERIFY(!media.span);
        Thumbnails provider(&deck);
        const auto rendered = provider.requestImage(deck.renderId(0), nullptr, QSize(320, 180));
        QCOMPARE(rendered.pixelColor(0, 0), QColor(Qt::red));
        QCOMPARE(rendered.pixelColor(0, 179), QColor(Qt::blue));
        const auto transition = rendered.pixelColor(0, 89);
        QVERIFY(transition.red() > 80 && transition.blue() > 80);
        // Only the stretched background is blurred; the foreground remains sharp.
        QCOMPARE(rendered.pixelColor(160, 80), QColor(Qt::red));
        QCOMPARE(rendered.pixelColor(160, 100), QColor(Qt::blue));
        const auto background = provider.requestImage(deck.renderId(0) + "/background", nullptr,
                                                       QSize(320, 180));
        QVERIFY(background.pixelColor(160, 80).blue() > 20);
        QImage large(3840, 2160, QImage::Format_ARGB32_Premultiplied);
        {
            QPainter painter(&large);
            paintSlide(&painter, large.rect(), deck.slideSource(), deck.baseDir(), deck.palette());
        }
        QCOMPARE(large.pixelColor(1920, 960), QColor(Qt::red));
        QVERIFY(large.pixelColor(0, 1074).blue() > 80);
        deck.matchImageBackground(false);
        QCOMPARE(parseMedia(deck.slideSource(), deck.baseDir()).background, QString("theme"));
        deck.undo();
        QCOMPARE(parseMedia(deck.slideSource(), deck.baseDir()).background, QString("blur"));
        deck.undo();
        QCOMPARE(deck.source(), original);
        // Transparent artwork should reveal the theme, without black blur fringes.
        portrait.fill(Qt::transparent);
        QVERIFY(portrait.save(tmp.path() + "/images/transparent.png"));
        deck.editSlide("![fit background=blur](transparent.png)");
        QCOMPARE(provider.requestImage(deck.renderId(0), nullptr, QSize(320, 180)).pixelColor(0, 0),
                 deck.background());
    }
    void blurredVideoBackground() {
        QTemporaryDir tmp;
        QVERIFY(QDir().mkpath(tmp.path() + "/images"));
        QVERIFY(QDir().mkpath(tmp.path() + "/videos"));
        QProcess ffmpeg;
        ffmpeg.start("ffmpeg", {"-v", "error", "-f", "lavfi", "-i",
            "color=c=blue:s=90x160:d=0.2", "-c:v", "libx264", "-pix_fmt", "yuv420p",
            tmp.path() + "/videos/demo.mp4"});
        QVERIFY(ffmpeg.waitForFinished(30000));
        QCOMPARE(ffmpeg.exitCode(), 0);
        QImage poster(90, 160, QImage::Format_RGB32);
        poster.fill(Qt::green);
        QVERIFY(poster.save(tmp.path() + "/images/poster.png"));
        const QString example = "```markdown\n![span](example.mp4)\n```\n\n";
        write(tmp.path() + "/talk.md", example +
            "![span loop muted autoplay=false poster=poster.png alt=\"A span of time\"](demo.mp4)");
        Deck deck;
        QVERIFY(deck.loadPath(tmp.path() + "/talk.md"));
        const QString original = deck.source();
        deck.setMediaBackground("blur");
        QVERIFY(deck.slideSource().startsWith(example));
        QVERIFY(deck.slideSource().contains("alt=\"A span of time\""));
        auto media = parseMedia(deck.slideSource(), deck.baseDir());
        QVERIFY(media.error.isEmpty());
        QVERIFY(media.video && !media.span && media.loop && media.muted && !media.autoplay);
        QCOMPARE(media.background, QString("blur"));
        QCOMPARE(media.poster, tmp.path() + "/images/poster.png");
        deck.undo();
        QCOMPARE(deck.source(), original);

        // A custom poster remains in the foreground; the blur comes from the video.
        deck.editSlide("![fit background=blur poster=poster.png](demo.mp4)");
        Thumbnails provider(&deck);
        auto rendered = provider.requestImage(deck.renderId(0), nullptr, QSize(320, 180));
        const QColor blue = rendered.pixelColor(0, 0);
        QVERIFY(blue.blue() > 245 && blue.red() < 10 && blue.green() < 10);
        QCOMPARE(rendered.pixelColor(160, 90), QColor(Qt::green));
        const QString firstFrame = ensurePoster(media.path, deck.baseDir());
        QVERIFY(!firstFrame.isEmpty());
        const auto modified = QFileInfo(firstFrame).lastModified();
        // Rendering again reuses the extracted first frame, independent of playback.
        QCOMPARE(ensurePoster(media.path, deck.baseDir()), firstFrame);
        QCOMPARE(QFileInfo(firstFrame).lastModified(), modified);

        QVERIFY(deck.exportPdf(tmp.path() + "/talk.pdf"));
        QPdfDocument pdf;
        QCOMPARE(pdf.load(tmp.path() + "/talk.pdf"), QPdfDocument::Error::None);
        const auto page = pdf.render(0, QSize(320, 180));
        QVERIFY(page.pixelColor(0, 0).blue() > 245);
        QVERIFY(nearColor(page.pixelColor(160, 90), QColor(Qt::green)));
        deck.editSlide("![span loop poster=poster.png](demo.mp4)");
        deck.matchImageBackground(true);
        media = parseMedia(deck.slideSource(), deck.baseDir());
        QVERIFY(media.video && !media.span && media.loop);
        QCOMPARE(media.background, QString("auto"));
        rendered = provider.requestImage(deck.renderId(0), nullptr, QSize(320, 180));
        QVERIFY(rendered.pixelColor(0, 0).blue() > 245);
        QVERIFY(rendered.pixelColor(0, 0).green() < 10);
        QCOMPARE(rendered.pixelColor(160, 90), QColor(Qt::green));
        QVERIFY(deck.exportPdf(tmp.path() + "/matched.pdf"));
        QPdfDocument matched;
        QCOMPARE(matched.load(tmp.path() + "/matched.pdf"), QPdfDocument::Error::None);
        QVERIFY(matched.render(0, QSize(320, 180)).pixelColor(0, 0).blue() > 245);
        deck.editSlide("![fit background=blur](demo.mp4)");
        rendered = provider.requestImage(deck.renderId(0), nullptr, QSize(320, 180));
        QVERIFY(rendered.pixelColor(0, 0).blue() > 245);
        QVERIFY(rendered.pixelColor(160, 90).blue() > 245);
        deck.setMediaBackground("theme");
        rendered = provider.requestImage(deck.renderId(0), nullptr, QSize(320, 180));
        QCOMPARE(rendered.pixelColor(0, 0), deck.background());
    }
    void backgroundAndCache() {
        QTemporaryDir tmp;
        QDir().mkpath(tmp.path() + "/images");
        QImage artwork(100, 100, QImage::Format_ARGB32);
        artwork.fill(QColor("#f8f5f2"));
        {
            QPainter painter(&artwork);
            painter.fillRect(QRect(5, 5, 90, 90), Qt::black);
        }
        QVERIFY(artwork.save(tmp.path() + "/images/art.png"));
        write(tmp.path() + "/talk.md", "![fit](art.png)");
        Deck d;
        QVERIFY(d.loadPath(tmp.path() + "/talk.md"));
        QString original = d.source();
        Thumbnails defaults(&d);
        QSize defaultSize;
        QCOMPARE(
            defaults.requestImage(d.renderId(0), &defaultSize, QSize(320, 180)).pixelColor(0, 0),
            QColor("#f8f5f2"));
        d.editSlide("![](art.png)");
        QCOMPARE(
            defaults.requestImage(d.renderId(0), &defaultSize, QSize(320, 180)).pixelColor(0, 0),
            QColor("#f8f5f2"));
        d.undo();
        d.matchImageBackground(true);
        QCOMPARE(parseMedia(d.slideSource(), d.baseDir()).background, QString("auto"));
        Thumbnails provider(&d);
        QSize size;
        QString id = d.renderId(0);
        auto image = provider.requestImage(id, &size, QSize(320, 180));
        QCOMPARE(image.pixelColor(0, 0), QColor("#f8f5f2"));
        QElapsedTimer timer;
        timer.start();
        for (int i = 0; i < 1000; ++i)
            QCOMPARE(provider.requestImage(id, &size, QSize(320, 180)), image);
        qInfo() << "1000 cached slide requests:" << timer.elapsed() << "ms";
        d.matchImageBackground(false);
        QCOMPARE(provider.requestImage(d.renderId(0), &size, QSize(320, 180)).pixelColor(0, 0),
                 d.background());
        d.undo();
        d.undo();
        QCOMPARE(d.source(), original);
        artwork.fill(Qt::transparent);
        QVERIFY(artwork.save(tmp.path() + "/images/art.png"));
        d.matchImageBackground(true);
        QCOMPARE(provider.requestImage(d.renderId(0), &size, QSize(320, 180)).pixelColor(0, 0),
                 d.background());
        QSignalSpy resets(&d, &QAbstractItemModel::modelReset);
        d.editSlide("# Updated");
        QCOMPARE(resets.count(), 0);
    }
    void syntaxColors() {
        Deck deck;
        QTextDocument doc;
        doc.setMarkdown("# Ruby\n\n```ruby\nclass Post\n  # café\n  puts "
                        "\"héllo\"\nend\n```\n\nPlain text\n\n```javascript\nconst n = 42;\n```\n");
        QString original = doc.toPlainText();
        highlightCode(doc, deck.palette());
        QCOMPARE(doc.toPlainText(), original);
        auto colorAt = [&](QString token) {
            QTextCursor cursor(&doc);
            cursor.setPosition(original.indexOf(token));
            cursor.movePosition(QTextCursor::NextCharacter, QTextCursor::KeepAnchor);
            return cursor.charFormat().foreground().color();
        };
        QCOMPARE(colorAt("class"), QColor(deck.palette()["magenta"].toString()));
        QCOMPARE(colorAt("héllo"), QColor(deck.palette()["green"].toString()));
        QCOMPARE(colorAt("const"), QColor(deck.palette()["magenta"].toString()));
        QCOMPARE(colorAt("42"), QColor(deck.palette()["red"].toString()));
        auto palette = deck.palette();
        palette["green"] = "#123456";
        highlightCode(doc, palette);
        QCOMPARE(colorAt("héllo"), QColor("#123456"));
        QTextDocument plain;
        plain.setMarkdown("```unknownlanguage\nclass Post\n```\n\n```\nclass Plain\n```");
        original = plain.toPlainText();
        highlightCode(plain, palette);
        QCOMPARE(plain.toPlainText(), original);
    }
    void tablesKeepColumnAlignmentAndRules() {
        Deck deck;
        QTextDocument doc;
        layoutSlideText(doc, "| Plan | Price | Seats |\n| --- | :---: | ---: |\n| Basic | $9 | 1 |\n| Team | $29 | 10 |",
                        deck.palette(), 60, 1660, true, false);
        QTextTable *table = nullptr;
        for (auto it = doc.rootFrame()->begin(); !it.atEnd() && !table; ++it)
            table = qobject_cast<QTextTable *>(it.currentFrame());
        QVERIFY(table);
        QCOMPARE(table->rows(), 3);
        // Sized to its content, not stretched across the slide.
        QVERIFY2(doc.documentLayout()->frameBoundingRect(table).width() < 1660 / 2,
                 qPrintable(QString::number(doc.documentLayout()->frameBoundingRect(table).width())));
        const Qt::Alignment expected[] = {Qt::AlignLeft, Qt::AlignHCenter, Qt::AlignRight};
        for (int row = 0; row < table->rows(); ++row)
            for (int column = 0; column < 3; ++column)
                QCOMPARE(table->cellAt(row, column).firstCursorPosition().blockFormat().alignment() &
                             Qt::AlignHorizontal_Mask, expected[column]);
        auto rule = [&](int row) { return table->cellAt(row, 0).format().toTableCellFormat(); };
        QCOMPARE(rule(0).bottomBorderBrush().color(), QColor(deck.palette()["accent"].toString()));
        QVERIFY(rule(0).bottomBorder() > rule(1).bottomBorder());
        QCOMPARE(rule(2).bottomBorder(), 0.0);
    }
    void tableCellsKeepExtraSpaces() {
        Deck deck;
        auto width = [&](const QString &markdown) {
            QTextDocument doc;
            layoutSlideText(doc, markdown, deck.palette(), 60, 1660, true, false);
            return doc.idealWidth();
        };
        const qreal plain = width("| A | B |\n| --- | ---: |\n| x | 1 |");
        QCOMPARE(width("|A|B|\n|---|---:|\n|x|1|"), plain);
        QVERIFY(width("| A | B |\n| --- | ---: |\n| x |    1 |") > plain);
        QVERIFY(width("| A      | B |\n| --- | ---: |\n| x | 1 |") > plain);
        QTextDocument code;
        layoutSlideText(code, "| A | B |\n| --- | --- |\n| `a  |  b` | 1 |", deck.palette(), 60, 1660, true, false);
        QVERIFY(code.toPlainText().contains("a  |  b"));
    }
    void tablesWithoutOuterPipesAlignLeft() {
        Deck deck;
        QImage table(1920, 1080, QImage::Format_ARGB32);
        {
            QPainter painter(&table);
            paintSlide(&painter, table.rect(), "# Tools\n\nTool | Use\n--- | ---\ncheck | Find problems",
                       QDir::tempPath(), deck.palette());
        }
        // The headline sits above the table, so a left edge near the margin means it was left aligned.
        int left = table.width();
        for (int y = 0; y < table.height() / 3; ++y)
            for (int x = 0; x < left; ++x)
                if (table.pixelColor(x, y) != table.pixelColor(0, 0)) left = x;
        QVERIFY2(left < 200, qPrintable(QString::number(left)));
    }
    void headlineFormattingStaysLocal() {
        Deck deck;
        const QStringList markedWords{"_Ruby_", "*Ruby*", "**Ruby**", "~~Ruby~~", "`Ruby`"};
        for (int level : {1, 2, 3, 4, 5, 6}) {
            for (const auto &word : markedWords) {
                QTextDocument doc;
                layoutSlideText(doc, QString(level, '#') + " No more " + word + " programmers,\n" +
                    QString(level, '#') + " just programmers\n\nPlain text", deck.palette(), 60, 1660, true, false);
                auto formatAt = [&](int position) {
                    QTextCursor cursor(&doc);
                    cursor.setPosition(position);
                    cursor.movePosition(QTextCursor::NextCharacter, QTextCursor::KeepAnchor);
                    return cursor.charFormat();
                };
                const auto plain = doc.toPlainText();
                const int firstHeadingEnd = plain.indexOf('\n');
                const int ruby = plain.indexOf("Ruby");
                const int expectedSize = qRound(60 * (level == 1 ? 1.8 : 1.25));
                for (int i = 0; i < firstHeadingEnd; ++i) {
                    const auto format = formatAt(i);
                    QVERIFY2(format.fontWeight() >= QFont::Bold, qPrintable(word + " at " + QString::number(i)));
                    QCOMPARE(format.intProperty(QTextFormat::FontPixelSize), expectedSize);
                    QCOMPARE(format.fontUnderline(), word == "_Ruby_" && i >= ruby && i < ruby + 4);
                    QCOMPARE(format.fontItalic(), word == "*Ruby*" && i >= ruby && i < ruby + 4);
                    QCOMPARE(format.fontStrikeOut(), word == "~~Ruby~~" && i >= ruby && i < ruby + 4);
                }
                const auto nextHeading = formatAt(plain.indexOf("just"));
                QCOMPARE(nextHeading.intProperty(QTextFormat::FontPixelSize), expectedSize);
                QVERIFY(nextHeading.fontWeight() >= QFont::Bold);
                // Qt's relative heading size can override FontPixelSize during
                // layout. Check the actual fonts used to draw each glyph run.
                doc.documentLayout()->documentSize();
                const auto referenceBlock = doc.findBlock(plain.indexOf("just"));
                const auto referenceRuns = referenceBlock.layout()->glyphRuns(0, referenceBlock.length() - 1);
                QVERIFY2(!referenceRuns.isEmpty(), qPrintable(QString("Heading %1, %2, block [%3], position %4, text [%5]")
                    .arg(level).arg(word, referenceBlock.text()).arg(plain.indexOf("just")).arg(plain)));
                const auto reference = referenceRuns.first().rawFont();
                for (const auto &run : doc.begin().layout()->glyphRuns(0, doc.begin().length() - 1)) {
                    QCOMPARE(run.rawFont().pixelSize(), reference.pixelSize());
                    QCOMPARE(run.rawFont().weight(), reference.weight());
                }
                const auto body = formatAt(plain.indexOf("Plain"));
                QCOMPARE(body.fontWeight(), QFont::Normal);
                QCOMPARE(body.intProperty(QTextFormat::FontPixelSize), 60);
            }
        }
    }
    void rustSyntaxColors() {
        Deck deck;
        for (const QString &language : {QString("rust"), QString("rs"), QString("Rust")}) {
            QTextDocument doc;
            doc.setMarkdown("```" + language + "\nfn main() {\n  // café\n"
                            "  let answer: u32 = 42;\n  println!(\"héllo\");\n}\n```\n");
            const QString original = doc.toPlainText();
            highlightCode(doc, deck.palette());
            QCOMPARE(doc.toPlainText(), original);
            auto colorAt = [&](const QString &token) {
                QTextCursor cursor(&doc);
                cursor.setPosition(original.indexOf(token));
                cursor.movePosition(QTextCursor::NextCharacter, QTextCursor::KeepAnchor);
                return cursor.charFormat().foreground().color();
            };
            QCOMPARE(colorAt("fn"), QColor(deck.palette()["magenta"].toString()));
            QCOMPARE(colorAt("let"), QColor(deck.palette()["magenta"].toString()));
            QCOMPARE(colorAt("u32"), QColor(deck.palette()["yellow"].toString()));
            QCOMPARE(colorAt("42"), QColor(deck.palette()["red"].toString()));
            QCOMPARE(colorAt("héllo"), QColor(deck.palette()["green"].toString()));
            QCOMPARE(colorAt("café"), QColor(deck.palette()["dark_foreground"].toString()));
        }
    }
    void plainLineBreaks() {
        Deck deck;
        auto render = [&](const QString &source) {
            QImage image(960, 540, QImage::Format_ARGB32_Premultiplied);
            QPainter painter(&image);
            paintSlide(&painter, image.rect(), source, "/tmp", deck.palette());
            return image;
        };
        QString cities = "San Clarita\nChicago\nVirginia\nCopenhagen\nAmsterdam\nSingapore\nSydney";
        QString explicitBreaks = cities;
        explicitBreaks.replace("\n", "\\\n");
        QCOMPARE(render(cities), render(explicitBreaks));
        QString crlf = cities;
        crlf.replace("\n", "\r\n");
        QCOMPARE(render(crlf), render(explicitBreaks));
        QString cr = cities;
        cr.replace("\n", "\r");
        QCOMPARE(render(cr), render(explicitBreaks));
        QCOMPARE(render("`one`\n`two`"), render("`one`\\\n`two`"));
    }
    void svgStaysSharp() {
        QTemporaryDir tmp;
        QVERIFY(QDir().mkpath(tmp.path() + "/images"));
        // An SVG declaring a small size, as icons and design-tool exports usually do.
        write(tmp.path() + "/images/chart.svg",
              "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 400 240\">"
              "<rect x=\"20\" y=\"140\" width=\"60\" height=\"80\" fill=\"#7aa2f7\"/>"
              "<text x=\"20\" y=\"30\" font-size=\"20\" fill=\"#c0caf5\">Requests per "
              "second</text></svg>");
        // Loaded for a slide, it takes the slide's size rather than its declared 400 by 240.
        const QImage loaded =
            readSizedImage(tmp.path() + "/images/chart.svg", QSize(1780, 980), false);
        QCOMPARE(loaded.size(), QSize(1633, 980));
        // Alone on a slide, it stays vector in a PDF: its text is text, and no picture is embedded.
        write(tmp.path() + "/talk.md", "![fit](chart.svg)\n");
        Deck deck;
        QVERIFY(deck.loadPath(tmp.path() + "/talk.md"));
        QVERIFY(deck.exportPdf(tmp.path() + "/vector.pdf"));
        QPdfDocument pdf;
        QCOMPARE(pdf.load(tmp.path() + "/vector.pdf"), QPdfDocument::Error::None);
        QVERIFY(pdf.getAllText(0).text().contains("Requests per second"));
        QFile file(tmp.path() + "/vector.pdf");
        QVERIFY(file.open(QIODevice::ReadOnly));
        QVERIFY(!file.readAll().contains("/Subtype /Image"));
        // A placed logo has no softening even beside text, so it should remain vector too.
        deck.editSource("# Growth\n\n![position=bottom-right size=20%](chart.svg)\n");
        QVERIFY(deck.exportPdf(tmp.path() + "/placed.pdf"));
        QFile placed(tmp.path() + "/placed.pdf");
        QVERIFY(placed.open(QIODevice::ReadOnly));
        QVERIFY(!placed.readAll().contains("/Subtype /Image"));
        // Under an ordinary headline it is still softened, from a sharp full-size copy.
        deck.editSource("![fit](chart.svg)\n\n# Growth\n");
        QVERIFY(deck.exportPdf(tmp.path() + "/softened.pdf"));
        QFile softened(tmp.path() + "/softened.pdf");
        QVERIFY(softened.open(QIODevice::ReadOnly));
        const QByteArray bytes = softened.readAll();
        QVERIFY(bytes.contains("/Subtype /Image"));
        QVERIFY(!bytes.contains("/Width 400"));
    }
    void workSizesToTheMachine() {
        const qint64 mb = 1 << 20, gb = 1LL << 30;
        // A 32-core workstation with 20 GB free renders on its cap; a 4-core one on its cores.
        QCOMPARE(budget::fit(32, 20 * gb, 200 * mb, 16, 0.4, 0, 1), 16);
        QCOMPARE(budget::fit(4, 20 * gb, 200 * mb, 16, 0.4, 0, 1), 4);
        // A small machine is held to what its free memory fits, never below the minimum.
        QCOMPARE(budget::fit(32, 2 * gb, 200 * mb, 16, 0.6, 0, 1), 6);
        QCOMPARE(budget::fit(32, 512 * mb, 200 * mb, 16, 0.4, 0, 1), 1);
        // A 4K encoder's fixed cost leaves a 2 GB machine one thread, a big one many.
        QCOMPARE(budget::fit(32, 2 * gb, 100 * mb, 16, 0.6, 1200 * mb, 1), 1);
        QCOMPARE(budget::fit(32, 20 * gb, 100 * mb, 16, 0.6, 1200 * mb, 1), 16);
        // Unknown memory falls back to the core count.
        QCOMPARE(budget::fit(32, -1, 200 * mb, 16, 0.4, 0, 1), 16);
        QVERIFY(budget::availableBytes() > 0);
    }
    void pdfPreserves4kDetailAndReusesImages() {
        QTemporaryDir tmp;
        QVERIFY(QDir().mkpath(tmp.path() + "/images"));
        QImage detail(3840, 2160, QImage::Format_RGB32);
        for (int y = 0; y < detail.height(); ++y) {
            auto row = reinterpret_cast<QRgb *>(detail.scanLine(y));
            for (int x = 0; x < detail.width(); ++x)
                row[x] = x % 2 ? qRgb(255, 0, 0) : qRgb(0, 0, 255);
        }
        QVERIFY(detail.save(tmp.path() + "/images/detail.png"));
        write(tmp.path() + "/talk.md", "![span](detail.png)\n");
        Deck deck;
        QVERIFY(deck.loadPath(tmp.path() + "/talk.md"));
        QVERIFY(deck.exportPdf(tmp.path() + "/one.pdf"));
        deck.editSource("![span](detail.png)\n---\n![span](detail.png)\n");
        QVERIFY(deck.exportPdf(tmp.path() + "/two.pdf"));
        QPdfDocument pdf;
        QCOMPARE(pdf.load(tmp.path() + "/two.pdf"), QPdfDocument::Error::None);
        QCOMPARE(pdf.pageCount(), 2);
        const auto rendered = pdf.render(0, QSize(3840, 2160));
        QVERIFY(!rendered.isNull());
        // One-pixel red/blue stripes catch the old 2560px cap: every stripe must survive at
        // 4K. JPEG is allowed to shift each channel by a few levels, not to blur stripes.
        for (int x = 100; x < 300; ++x) {
            const QColor got = rendered.pixelColor(x, 100), want = detail.pixelColor(x, 100);
            QVERIFY2(qAbs(got.red() - want.red()) < 24 && qAbs(got.green() - want.green()) < 24 &&
                     qAbs(got.blue() - want.blue()) < 24,
                     qPrintable(QString("x=%1 got %2 want %3").arg(x).arg(got.name(), want.name())));
        }
        QVERIFY(QFileInfo(tmp.path() + "/two.pdf").size() <
                QFileInfo(tmp.path() + "/one.pdf").size() + 5000);
        QFile file(tmp.path() + "/two.pdf");
        QVERIFY(file.open(QIODevice::ReadOnly));
        const auto bytes = file.readAll();
        QVERIFY(bytes.contains("/DCTDecode")); // Pictures are JPEG, at full 4K.
        QVERIFY(bytes.contains("/Width 3840"));
        QVERIFY(bytes.contains("/Height 2160"));
        // A portrait in Span must embed only its visible center, not hidden pixels.
        QImage portrait(2160, 3840, QImage::Format_RGB32);
        portrait.fill(Qt::blue);
        {
            QPainter painter(&portrait);
            painter.fillRect(0, 1300, 2160, 1240, Qt::red);
        }
        QVERIFY(portrait.save(tmp.path() + "/images/portrait.png"));
        deck.editSource("![span](portrait.png)\n");
        QVERIFY(deck.exportPdf(tmp.path() + "/crop.pdf"));
        QFile cropped(tmp.path() + "/crop.pdf");
        QVERIFY(cropped.open(QIODevice::ReadOnly));
        const auto croppedBytes = cropped.readAll();
        QVERIFY(croppedBytes.contains("/Width 2160"));
        QVERIFY(croppedBytes.contains("/Height 1215"));
        QPdfDocument croppedPdf;
        QCOMPARE(croppedPdf.load(tmp.path() + "/crop.pdf"), QPdfDocument::Error::None);
        const auto croppedPage = croppedPdf.render(0, QSize(384, 216));
        QVERIFY(nearColor(croppedPage.pixelColor(190, 1), QColor(Qt::red)));
        QVERIFY(nearColor(croppedPage.pixelColor(190, 214), QColor(Qt::red)));
    }
    void renderAndPdf() {
        QTemporaryDir tmp;
        Deck d;
        d.editSource("# Theme\n\n---\n\n> A quote with **emphasis**.\n\n— "
                     "Author\n\n---\n\n```ruby\nclass Post\n  belongs_to "
                     ":author\nend\n```\n");
        QVERIFY(d.renderImages(tmp.path() + "/render"));
        QImage image(tmp.path() + "/render/slide-001.png");
        QCOMPARE(image.size(), QSize(1920, 1080));
        QCOMPARE(image.pixelColor(0, 0), d.background());
        // Rendering for PowerPoint stores opaque slides as JPEG and names them so.
        QVERIFY(d.renderImages(tmp.path() + "/powerpoint", 1920, true));
        QVERIFY(!QFile::exists(tmp.path() + "/powerpoint/slide-001.png"));
        QImageReader jpeg(tmp.path() + "/powerpoint/slide-001.jpg");
        QCOMPARE(jpeg.format(), QByteArray("jpeg"));
        QFile manifest(tmp.path() + "/powerpoint/slides.json");
        QVERIFY(manifest.open(QIODevice::ReadOnly));
        QCOMPARE(QJsonDocument::fromJson(manifest.readAll())["slides"][0]["image"].toString(), QString("slide-001.jpg"));
        QVERIFY(nearColor(QImage(tmp.path() + "/powerpoint/slide-001.jpg").pixelColor(0, 0), d.background()));
        QVERIFY(d.exportPptx(tmp.path() + "/talk.pptx"));
        QVERIFY(d.exportPdf(tmp.path() + "/talk.pdf"));
        QPdfDocument pdf;
        QCOMPARE(pdf.load(tmp.path() + "/talk.pdf"), QPdfDocument::Error::None);
        QCOMPARE(pdf.pageCount(), 3);
    }
    void missingMediaDoesNotOverwriteExport() {
        QTemporaryDir tmp;
        QString path = tmp.path() + "/talk.pdf";
        write(path, "existing");
        Deck d;
        d.editSource("![](does-not-exist.png)");
        QVERIFY(!d.exportPdf(path));
        QFile f(path);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray("existing"));
    }
    void translatorFallsBackToEnglish() {
        LanguageGuard guard;
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Save").isNull());
    }

    void translatorFollowsTheLanguageFile() {
        LanguageGuard guard;
        QTemporaryDir dir;
        writeFile(dir.path() + "/language", "pt-BR\n");
        writeFile(dir.path() + "/pt.json", R"({"Save": "Guardar", "Open": "Abrir"})");
        writeFile(dir.path() + "/pt-BR.json", R"({"Save": "Salvar"})");

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("pt-BR"));
        QCOMPARE(translator.translate("Main", "Save"), QString("Salvar"));
        QCOMPARE(translator.translate("Main", "Open"), QString("Abrir"));
        QVERIFY(translator.translate("Main", "Quit").isNull());
    }

    void translatorFollowsAFirstPick() {
        LanguageGuard guard;
        QTemporaryDir dir;
        Translator translator(dir.path() + "/omarchy/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        // Omarchy may create the file's directory only when a language is first picked.
        QVERIFY(QDir(dir.path()).mkpath("omarchy"));
        writeFile(dir.path() + "/omarchy/language", "da\n");
        QTRY_COMPARE(translator.language(), QString("da"));
    }

    void translatorPicksPluralForms() {
        LanguageGuard guard;
        QTemporaryDir dir;
        writeFile(dir.path() + "/language", "ru\n");
        writeFile(dir.path() + "/ru.json", R"({"%n items": {"one": "%n элемент", "few": "%n элемента", "many": "%n элементов", "other": "%n элемента"}})");

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%n items", nullptr, 21), QString("%n элемент"));
        QCOMPARE(translator.translate("Main", "%n items", nullptr, 22), QString("%n элемента"));
        QCOMPARE(translator.translate("Main", "%n items", nullptr, 25), QString("%n элементов"));
        QCOMPARE(Translator::pluralCategory("ar", 11), QString("many"));

        // A language without the string counts with English's rules, not its own.
        writeFile(dir.path() + "/language", "ja\n");
        writeFile(dir.path() + "/en.json", R"({"%n items": {"one": "%n item", "other": "%n items"}})");
        Translator japanese(dir.path() + "/language", dir.path());
        QCOMPARE(japanese.translate("Main", "%n items", nullptr, 1), QString("%n item"));
        QCOMPARE(Translator::pluralCategory("ja", 1), QString("other"));
    }

    void englishCatalogMatchesTheSources() {
        // en.json is the source translators work from: every text the
        // sources translate is in it, as itself or (when a count is passed)
        // as its English plural forms, and nothing else is.
        QStringList problems;
        const QMap<QString, bool> used = translatables(sourceFolder(), &problems);
        QVERIFY(used.size() > 100);
        QVERIFY(used.value("%Ln slides selected"));
        const QJsonObject english = readCatalog(sourceFolder() + "/i18n/en.json", &problems);
        for (auto it = used.begin(); it != used.end(); ++it) {
            const QJsonValue value = english.value(it.key());
            if (value.isUndefined())
                problems << "missing from en.json: " + it.key();
            else if (it.value() && (value.toObject().keys() != QStringList{"one", "other"}
                                    || value.toObject().value("other").toString() != it.key()))
                problems << "counted, so needs its one and other forms: " + it.key();
            else if (!it.value() && value.toString() != it.key())
                problems << "should be itself: " + it.key();
        }
        for (const QString &key : english.keys())
            if (!used.contains(key))
                problems << "in en.json but no source translates it: " + key;
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void catalogsMatchTheEnglishOne() {
        QStringList problems = catalogProblems(sourceFolder() + "/i18n");
        // Every language has its catalog, empty until the sync fills it: the
        // sync only changes catalogs that exist, and only these are compiled in.
        for (const QString &code : languageCodes())
            if (!QFileInfo::exists(sourceFolder() + "/i18n/" + code + ".json"))
                problems << code + ".json: missing";
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void catalogChecksCatchBrokenTranslations() {
        QTemporaryDir dir;
        writeFile(dir.filePath("en.json"), R"({"Open": "Open", "Open %1": "Open %1",
                                              "%Ln items": {"one": "%Ln item", "other": "%Ln items"},
                                              "%Ln items in %1": {"one": "%Ln item in %1", "other": "%Ln items in %1"}})");
        // Polish needs one, few, many and other; a form may say "one" in
        // words, but not drop the document.
        writeFile(dir.filePath("pl.json"), R"({"Open": "Otwórz", "Open %1": "Otwórz",
                                              "%Ln items": {"one": "jeden element", "few": "%Ln elementy", "other": "%Ln elementu"},
                                              "%Ln items in %1": {"one": "jeden element", "few": "%Ln elementy w %1",
                                                                  "many": "%Ln elementów w %1", "other": "%Ln elementu w %1"}})");
        writeFile(dir.filePath("da.json"), R"({"Open": " ", "Open %1": "Åbn %1",
                                              "%Ln items": {"one": "ét element", "other": "  "},
                                              "%Ln items in %1": {"one": "%Ln element i %1", "other": "%Ln elementer i %1"}})");
        // German hasn't caught up yet: one string still to translate and one
        // the English has since dropped.
        writeFile(dir.filePath("de.json"), R"({"Open": "Öffnen", "Opened": "Geöffnet"})");
        writeFile(dir.filePath("xx.json"), "{}");
        QStringList problems = catalogProblems(dir.path());
        problems.sort();
        QCOMPARE(problems, QStringList({"da: %Ln items: other needs a translation",
                                        "da: Open: needs a translation",
                                        "pl: %Ln items in %1: one has other placeholders than the English",
                                        "pl: %Ln items: needs exactly the plural forms few, many, one, other",
                                        "pl: Open %1: has other placeholders than the English",
                                        "xx.json: not one of Omarchy's language codes"}));
    }

    void everyCatalogIsCompiledIn() {
        QFile resources(sourceFolder() + "/resources.qrc");
        QVERIFY(resources.open(QIODevice::ReadOnly));
        const QString listed = QString::fromUtf8(resources.readAll());
        QStringList left;
        for (const QString &name : QDir(sourceFolder() + "/i18n").entryList({"*.json"}, QDir::Files))
            if (!listed.contains("<file>i18n/" + name + "</file>"))
                left << name;
        QVERIFY2(left.isEmpty(), qPrintable("not in resources.qrc: " + left.join(", ")));
    }

    void slidesRenderTheSameRightToLeft() {
        // An Arabic or Hebrew desktop turns the application right to left; a slide is the author's, and stays as written.
        QTemporaryDir tmp;
        QDir().mkpath(tmp.filePath("images"));
        QImage logo(40, 20, QImage::Format_RGB32);
        logo.fill(Qt::red);
        QVERIFY(logo.save(tmp.filePath("images/logo.png")));
        Deck deck;
        const QStringList slides{
            "# A headline\n\nWith a line below it",
            "- One point\n- Another point\n- A third",
            "| Left | Right |\n|:-----|------:|\n| a | 1 |\n| bb | 22 |\n\nText beside the table",
            "```\nint main() { return 0; }\n```",
            "> A quote, left as it was written",
            "# Placed\n\n![top-left 20%](images/logo.png)",
        };
        const auto guard = qScopeGuard([direction = QGuiApplication::layoutDirection()] {
            QGuiApplication::setLayoutDirection(direction);
        });
        for (const QString &source : slides) {
            QImage pictures[2];
            for (int rtl = 0; rtl < 2; ++rtl) {
                QGuiApplication::setLayoutDirection(rtl ? Qt::RightToLeft : Qt::LeftToRight);
                pictures[rtl] = QImage(960, 540, QImage::Format_ARGB32_Premultiplied);
                pictures[rtl].fill(Qt::transparent);
                QPainter painter(&pictures[rtl]);
                QString warning;
                paintSlide(&painter, pictures[rtl].rect(), source, tmp.path(), deck.palette(), &warning);
                QVERIFY2(warning.isEmpty(), qPrintable(warning));
            }
            QVERIFY2(pictures[0] == pictures[1], qPrintable("drawn differently right to left: " + source));
        }
    }
    void cachedTextFollowsTheLanguage() {
        // Parse errors are cached and the untitled name is made in C++, so neither is redone by QML's retranslation.
        LanguageGuard guard;
        QTemporaryDir dir;
        writeFile(dir.filePath("language"), "en\n");
        writeFile(dir.filePath("da.json"), R"({"Unknown position": "Ukendt placering", "Untitled": "Uden titel", "Unclosed code fence": "Uafsluttet kodeblok"})");
        Translator translator(dir.filePath("language"), dir.path());
        QCoreApplication::installTranslator(&translator);
        const auto uninstall = qScopeGuard([&] { QCoreApplication::removeTranslator(&translator); });
        Deck deck;
        QObject::connect(&translator, &Translator::changed, &deck, &Deck::retranslate);
        const QString slide = "![position=middle](images/x.png)";
        QCOMPARE(parseMedia(slide, dir.path()).error, QString("Unknown position"));
        // Edited within known boundaries, so the slide's leading --- is a rule, not front matter.
        deck.editSource("# One\n");
        deck.editSlide("---\n```\nunclosed");
        QCOMPARE(deck.status(), QString("Unclosed code fence"));
        QCOMPARE(deck.title(), QString("Untitled"));
        const QString renderId = deck.renderId(0);
        QSignalSpy changes(&deck, &Deck::changed);

        writeFile(dir.filePath("language"), "da\n");
        QTRY_COMPARE(deck.title(), QString("Uden titel"));
        QVERIFY(changes.count() > 0);
        QCOMPARE(parseMedia(slide, dir.path()).error, QString("Ukendt placering"));
        // A thumbnail's problem banner is drawn again, in Danish.
        QVERIFY(deck.renderId(0) != renderId);
        // The deck's own error, which an attempt to save names, is the same problem in the new language.
        QVERIFY(!deck.savePath(dir.filePath("talk.md")));
        QVERIFY2(deck.status().contains("Uafsluttet kodeblok"), qPrintable(deck.status()));
        // Undo checks known boundaries again, through the same cache.
        deck.undo();
        deck.redo();
        QCOMPARE(deck.status(), QString("Uafsluttet kodeblok"));
    }
    void windowFollowsTheLanguage() {
        if (qEnvironmentVariable("HYPE_GUI_TESTS") == "0") QSKIP("HYPE_GUI_TESTS=0 skips the window-level tests");
        LanguageGuard guard;
        QTemporaryDir dir;
        writeFile(dir.filePath("language"), "da\n");
        writeFile(dir.filePath("da.json"), R"({"Bold": "Fed", "Top left": "Øverst til venstre", "Cancel": "Annuller", "Discard": "Kassér",
                                              "%Ln slides selected": {"one": "%Ln dias valgt", "other": "%Ln dias valgt"}})");
        writeFile(dir.filePath("vi.json"), R"({"Bold": "Đậm", "Discard": "Hủy bỏ", "Cancel": "Hủy"})");
        Translator translator(dir.filePath("language"), dir.path());
        QCoreApplication::installTranslator(&translator);
        const auto uninstall = qScopeGuard([&] { QCoreApplication::removeTranslator(&translator); });
        Deck deck;
        deck.editSource("# First\n---\n# Last\n");
        QQuickStyle::setStyle("Basic");
        qmlRegisterType<SlideItem>("Hype", 1, 0, "SlideCanvas");
        qmlRegisterType<AppTheme>("Hype", 1, 0, "AppTheme");
        QQmlApplicationEngine engine;
        QObject::connect(&translator, &Translator::changed, &engine, &QQmlEngine::retranslate);
        engine.rootContext()->setContextProperty("deck", &deck);
        engine.addImageProvider("slides", new Thumbnails(&deck));
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        const auto close = qScopeGuard([&] {
            window->setProperty("allowClose", true);
            window->close();
        });
        auto bold = window->findChild<QObject *>("boldButton");
        QVERIFY(bold);
        QCOMPARE(bold->property("label").toString(), QString("Fed"));
        QCOMPARE(bold->property("description").toString(), QString("Fed (Ctrl+B)"));
        QVariant place;
        QVERIFY(QMetaObject::invokeMethod(window, "positionName", Q_RETURN_ARG(QVariant, place), Q_ARG(QVariant, "top-left")));
        QCOMPARE(place.toString(), QString("Øverst til venstre"));
        // A string Danish doesn't have yet shows in English.
        QCOMPARE(window->findChild<QObject *>("italicButton")->property("label").toString(), QString("Italic"));
        // The close dialog's buttons follow a live switch too, including to a language Qt has no catalog for.
        auto closeDialog = window->findChild<QObject *>("closeDialog");
        QVERIFY(closeDialog);
        auto buttons = [&] {
            QStringList texts;
            auto footer = closeDialog->property("footer").value<QQuickItem *>();
            for (auto *button : footer ? footer->findChildren<QQuickItem *>() : QList<QQuickItem *>())
                if (button->inherits("QQuickAbstractButton") && button->isVisible())
                    texts << button->property("text").toString();
            texts.sort();
            return texts;
        };
        QVERIFY(QMetaObject::invokeMethod(closeDialog, "open"));
        QTRY_COMPARE(buttons().size(), 2);
        QCOMPARE(buttons(), QStringList({"Annuller", "Kassér"}));
        writeFile(dir.filePath("language"), "vi\n");
        QTRY_COMPARE(buttons(), QStringList({"Hủy", "Hủy bỏ"}));
        // Discard still lets the window close.
        QVERIFY(!window->property("allowClose").toBool());
        for (auto *button : closeDialog->property("footer").value<QQuickItem *>()->findChildren<QQuickItem *>())
            if (button->inherits("QQuickAbstractButton") && button->property("text").toString() == "Hủy bỏ")
                QVERIFY(QMetaObject::invokeMethod(button, "click"));
        QTRY_VERIFY(window->property("allowClose").toBool());

        // Picking another language under Setup > Language changes the open window.
        writeFile(dir.filePath("language"), "en\n");
        QTRY_COMPARE(bold->property("label").toString(), QString("Bold"));
        QCOMPARE(bold->property("description").toString(), QString("Bold (Ctrl+B)"));
    }
};
QTEST_MAIN(HypeTests)
#include "tests.moc"
