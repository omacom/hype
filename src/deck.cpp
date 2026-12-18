#include "deck.h"
#include "apptheme.h"
#include "animationexport.h"
#include "blocks.h"
#include "budget.h"
#include "filedialog.h"
#include "fonts.h"
#include "images.h"
#include "pptx.h"
#include "renderer.h"
#include "templates.h"
#include <QCache>
#include <QClipboard>
#include <QCryptographicHash>
#include <QDataStream>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QFontDatabase>
#include <QFutureWatcher>
#include <QGuiApplication>
#include <QImageReader>
#include <QImageWriter>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QMimeData>
#include <QPainter>
#include <QPdfWriter>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScopeGuard>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QtConcurrentRun>
#include <atomic>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <malloc.h>

// Hype's free functions translate like its classes do; the Translator ignores the context.
static QString tr(const char *text) { return QCoreApplication::translate("Hype", text); }
#include <memory>

ParsedDeck parseDeck(const QString &source) {
    ParsedDeck result;
    int contentStart = source.startsWith(QChar(0xfeff)) ? 1 : 0;
    auto lineAt = [&](int offset, int *next) {
        int end = source.indexOf('\n', offset);
        *next = end < 0 ? source.size() : end + 1;
        QString line = source.mid(offset, (end < 0 ? source.size() : end) - offset);
        if (line.endsWith('\r'))
            line.chop(1);
        return line;
    };
    int next = 0;
    if (lineAt(contentStart, &next) == "---") {
        int offset = next;
        bool closed = false;
        while (offset < source.size()) {
            QString line = lineAt(offset, &next);
            if (line == "---") {
                contentStart = next;
                closed = true;
                break;
            }
            offset = next;
        }
        if (!closed) {
            result.error = tr("Front matter needs a closing ---");
            result.errorOffset = contentStart;
            result.slides.append({source, 0, int(source.size())});
            return result;
        }
    }
    result.header = source.left(contentStart);
    int start = contentStart, pos = start, fenceLength = 0, fenceStart = 0;
    QChar fence;
    static const QRegularExpression fenceRe("^ {0,3}(`{3,}|~{3,})(.*)$");
    while (pos < source.size()) {
        QString line = lineAt(pos, &next);
        auto match = fenceRe.match(line);
        if (match.hasMatch()) {
            QString run = match.captured(1);
            if (fenceLength == 0) {
                fence = run[0];
                fenceLength = run.size();
                fenceStart = pos;
            } else if (run[0] == fence && run.size() >= fenceLength &&
                       match.captured(2).trimmed().isEmpty())
                fenceLength = 0;
        } else if (fenceLength == 0 && line == "---") {
            result.slides.append({source.mid(start, pos - start), start, pos});
            start = next;
        }
        pos = next;
    }
    result.slides.append({source.mid(start), start, int(source.size())});
    result.definitions = definitionsIn(source.mid(contentStart));
    if (fenceLength && result.error.isEmpty()) {
        result.error = tr("Unclosed code fence");
        result.errorOffset = fenceStart;
    }
    return result;
}
QString scalar(const QString &header, const QString &key, const QString &fallback) {
    QRegularExpression re("^" + QRegularExpression::escape(key) + ":\\s*([^\\r\\n]*)$",
                          QRegularExpression::MultilineOption);
    auto m = re.match(header);
    if (!m.hasMatch())
        return fallback;
    QString value = m.captured(1).trimmed();
    if (value.startsWith('"') && value.endsWith('"')) {
        auto doc = QJsonDocument::fromJson(("[" + value + "]").toUtf8());
        if (doc.isArray() && doc.array().size())
            return doc.array()[0].toString();
    }
    if (value.startsWith('\'') && value.endsWith('\''))
        return value.mid(1, value.size() - 2).replace("''", "'");
    return value;
}
QString setScalar(QString header, const QString &key, const QString &value) {
    QByteArray json = QJsonDocument(QJsonArray{value}).toJson(QJsonDocument::Compact);
    QString line = key + ": " + QString::fromUtf8(json.mid(1, json.size() - 2));
    QRegularExpression re("^" + QRegularExpression::escape(key) + ":[^\\r\\n]*",
                          QRegularExpression::MultilineOption);
    auto match = re.match(header);
    if (match.hasMatch())
        header.replace(match.capturedStart(), match.capturedLength(), line);
    else if (header.isEmpty())
        header = "---\n" + line + "\n---\n";
    else {
        int end = header.lastIndexOf("---");
        header.insert(end, line + "\n");
    }
    return header;
}
// The first slide's problem, for a structure whose boundaries are already known.
static QString slidesError(const ParsedDeck &parsed) {
    for (const auto &slide : parsed.slides) {
        // A slide body cannot contain front matter. Prefix a plain line so
        // a leading --- is interpreted as a slide break instead.
        static thread_local QCache<QString, QString> errors(2 * 1024 * 1024);
        // Errors are in the window's language, so a language switch starts the cache over.
        const QString key = QString::number(translationGeneration()) + QChar(0) + slide.source;
        auto error = errors.object(key);
        if (!error) {
            error = new QString(parseDeck("Slide\n" + slide.source).error);
            errors.insert(key, error, qMax(1, int(key.size() * 2)));
            error = errors.object(key);
        }
        const QString problem = error ? *error : parseDeck("Slide\n" + slide.source).error;
        if (!problem.isEmpty())
            return problem;
    }
    return {};
}
// A new presentation, whose headline the window selects so typing replaces it.
// Writes the theme's colors into the header too, so the deck looks the same where the theme isn't installed.
static QString themedHeader(QString header, const QString &name, const QString &colorsPath) {
    header = setScalar(header, "theme", name);
    header.remove(QRegularExpression("^color_[a-z_]+:[^\\n]*\\n", QRegularExpression::MultilineOption));
    for (const auto &[key, value] : readThemeColors(colorsPath))
        header = setScalar(header, "color_" + key, value);
    return header;
}
// A new presentation starts in the desktop's current Omarchy theme.
static QString starterSource(const QMap<QString, QString> &themes) {
    QFile current(qEnvironmentVariable("XDG_STATE_HOME", QDir::homePath() + "/.local/state") +
                  "/omarchy/current/theme.name");
    QString name = current.open(QIODevice::ReadOnly) ? QString::fromUtf8(current.readAll()).trimmed() : QString();
    if (!themes.contains(name))
        name = "tokyo-night";
    return themedHeader(QString(), name, themes.value(name)) + "\n# " + tr("Your next idea") + "\n";
}
Deck::Deck(QObject *parent, const QString &exportProgram) : QAbstractListModel(parent),
    m_exportProgram(exportProgram.isEmpty() ? QCoreApplication::applicationFilePath() : exportProgram) {
    discoverThemes();
    m_source = starterSource(m_themes);
    m_parsed = parseDeck(m_source);
    m_saved = m_source;
    // Writers may truncate, or remove and recreate, the file; read it once they settle.
    m_reloadTimer.setSingleShot(true);
    m_reloadTimer.setInterval(50);
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, &m_reloadTimer, qOverload<>(&QTimer::start));
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, &m_reloadTimer, qOverload<>(&QTimer::start));
    // Thumbnails cache by slide source, so a picture replaced on disk needs its own refresh.
    m_mediaTimer.setSingleShot(true);
    m_mediaTimer.setInterval(100);
    connect(&m_mediaWatcher, &QFileSystemWatcher::fileChanged, &m_mediaTimer, qOverload<>(&QTimer::start));
    connect(&m_mediaWatcher, &QFileSystemWatcher::directoryChanged, &m_mediaTimer, qOverload<>(&QTimer::start));
    // An edit may name a picture kept deep in the template's folders, which is watched
    // only once a slide names it; the watches catch up when the typing pauses.
    m_watchTimer.setSingleShot(true);
    m_watchTimer.setInterval(500);
    connect(&m_watchTimer, &QTimer::timeout, this, &Deck::watchMedia);
    connect(this, &Deck::changed, &m_watchTimer, qOverload<>(&QTimer::start));
    connect(&m_mediaTimer, &QTimer::timeout, this, [this] {
        watchMedia();
        m_renderIds.clear();
        m_mediaCache.clear();
        m_sizeClock.invalidate();
        ++m_revision;
        notifyChanged();
    });
    connect(&m_reloadTimer, &QTimer::timeout, this, [this] {
        QFile file(m_path);
        if (m_path.isEmpty())
            return;
        if (!file.open(QIODevice::ReadOnly)) {
            m_externalChange = true;
            setStatus(tr("Presentation changed or was removed outside Hype."));
            return;
        }
        const QString disk = QString::fromUtf8(file.readAll());
        if (m_paletteStamp != templateStamp(true)) {
            // The template changed: every slide that uses it repaints.
            ++m_revision;
            notifyChanged();
        }
        if (disk != m_saved) {
            if (!dirty()) {
                reloadExternal(disk);
            } else {
                m_externalChange = true;
                setStatus(tr("Changed on disk. Save a copy or reopen to reload."));
            }
        }
        watch();
    });
}
// Where the slide being viewed went in an externally edited presentation: the same text if
// it survives, else the most similar slide among those that changed around it.
static int followSlide(const QVector<Slide> &before, const QVector<Slide> &after, int selected) {
    auto text = [](const Slide &slide) { return slide.source.trimmed(); };
    const QString current = text(before[selected]);
    int first = 0, last = after.size();
    while (first < qMin(before.size(), after.size()) && text(before[first]) == text(after[first]))
        ++first;
    while (last > first && before.size() - (after.size() - last) > first &&
           text(before[before.size() - 1 - (after.size() - last)]) == text(after[last - 1]))
        --last;
    if (selected < first)
        return selected;
    if (selected >= before.size() - (after.size() - last))
        return selected + after.size() - before.size();
    // With nothing in its place, the slide that followed it takes over.
    int best = qMin(first, int(after.size()) - 1), bestScore = -1;
    for (int i = first; i < last; ++i) {
        const QString candidate = text(after[i]);
        const int limit = qMin(current.size(), candidate.size());
        int head = 0, tail = 0;
        while (head < limit && current[head] == candidate[head])
            ++head;
        while (tail < limit - head && current[current.size() - 1 - tail] == candidate[candidate.size() - 1 - tail])
            ++tail;
        const int score = candidate == current ? INT_MAX : head + tail;
        if (score > bestScore || (score == bestScore && qAbs(i - selected) < qAbs(best - selected))) {
            best = i;
            bestScore = score;
        }
    }
    return qMax(0, best);
}
// Another program, often an agent, edited the file. Stay on the slide being viewed;
// undo restores the old text.
void Deck::reloadExternal(const QString &disk) {
    const int selected = followSlide(m_parsed.slides, parseDeck(disk).slides, m_selected);
    const bool unchanged = disk == m_source;
    m_saved = disk;
    m_externalChange = false;
    apply(disk, selected);
    // Matching text leaves the source alone, but the saved state changed.
    if (unchanged)
        notifyChanged();
    setStatus(tr("Reloaded external changes."));
}
int Deck::rowCount(const QModelIndex &parent) const { return parent.isValid() ? 0 : count(); }
QVariant Deck::data(const QModelIndex &index, int role) const {
    if (index.row() < 0 || index.row() >= count())
        return {};
    if (role == NumberRole)
        return index.row() + 1;
    return {};
}
QHash<int, QByteArray> Deck::roleNames() const { return {{NumberRole, "number"}}; }
QString Deck::slideSource() const { return slide(m_selected); }
static QString withoutSlidePadding(QString text) {
    // Strip boundary lines, not indentation or Markdown hard-break spaces.
    text.remove(QRegularExpression("^(?:[ \\t]*\\r?\\n)+"));
    text.remove(QRegularExpression("(?:\\r?\\n[ \\t]*)+$"));
    return text.trimmed().isEmpty() ? QString() : text;
}
QString Deck::slideText() const { return withoutSlidePadding(slideSource()); }
QString Deck::speakerNotes() const { return ::speakerNotes(slideSource()); }
QString Deck::slide(int i) const {
    return i >= 0 && i < count() ? m_parsed.slides[i].source : QString();
}
QString Deck::baseDir() const {
    return m_path.isEmpty() ? QDir::currentPath() : QFileInfo(m_path).absolutePath();
}
QString Deck::title() const {
    return scalar(m_parsed.header, "title",
                  m_path.isEmpty() ? tr("Untitled") : QFileInfo(m_path).completeBaseName());
}
void Deck::retranslate() {
    // Parse errors, problem banners and the untitled name were made in the old language.
    retranslateSlides();
    m_mediaCache.clear();
    m_renderIds.clear();
    // The same check that found the error, since a slide may begin with --- that only its boundaries explain. The
    // status line is a flash of a few seconds, so it is left to run out rather than shown again.
    if (!m_parsed.error.isEmpty())
        m_parsed.error = m_slideChecked ? slidesError(m_parsed) : parseDeck(m_source).error;
    ++m_revision;
    notifyChanged();
}
void Deck::setStatus(const QString &s) {
    m_status = s;
    if (!m_exporting && !m_exportStatus.isEmpty()) {
        m_exportStatus.clear();
        m_exportFailed = false;
        emit exportChanged();
    }
    emit statusChanged();
}
void Deck::apply(const QString &source, int selected, bool history, int anchor,
                 const ParsedDeck *structure) {
    if (source == m_source && !structure) {
        m_anchor = qBound(0, anchor < 0 ? selected : anchor, count() - 1);
        m_selected = qBound(0, selected, count() - 1);
        emit selectionChanged();
        return;
    }
    if (history) {
        m_undo.append({m_source, m_selected, m_anchor, m_parsed});
        if (m_undo.size() > 200)
            m_undo.removeFirst();
        m_redo.clear();
    }
    auto parsed = structure ? *structure : parseDeck(source);
    if (structure) {
        // Edits that bring their own slide boundaries may have moved or removed a definition.
        parsed.definitions = definitionsIn(source.mid(parsed.header.size()));
        parsed.error = slidesError(parsed);
    }
    const bool reset = parsed.slides.size() != count();
    QVector<int> modified;
    if (!reset)
        for (int i = 0; i < count(); ++i)
            if (parsed.slides[i].source != m_parsed.slides[i].source)
                modified.append(i);
    if (reset)
        beginResetModel();
    if (reset)
        m_renderIds.clear();
    m_source = source;
    m_parsed = parsed;
    m_slideChecked = structure;
    m_selected = qBound(0, selected, count() - 1);
    m_anchor = qBound(0, anchor < 0 ? selected : anchor, count() - 1);
    ++m_revision;
    if (reset)
        endResetModel();
    else
        for (int i : modified)
            emit dataChanged(index(i), index(i));
    notifyChanged();
    if (!m_parsed.error.isEmpty())
        setStatus(m_parsed.error);
}
void Deck::select(int index) {
    index = qBound(0, index, count() - 1);
    if (m_selected == index && m_anchor == index)
        return;
    m_selected = m_anchor = index;
    emit selectionChanged();
}
void Deck::extendSelection(int index) {
    index = qBound(0, index, count() - 1);
    if (m_selected == index)
        return;
    m_selected = index;
    emit selectionChanged();
}
void Deck::moveSelection(int direction) {
    if (direction < 0 && selectionFirst() > 0)
        dropSelection(selectionFirst() - 1);
    else if (direction > 0 && selectionLast() < count() - 1)
        dropSelection(selectionLast() + 2);
}
void Deck::dropSelection(int slot) {
    const int first = selectionFirst(), last = selectionLast(), length = selectionCount();
    if (slot < 0 || slot > count() || (slot >= first && slot <= last + 1))
        return;
    QStringList slides;
    for (const auto &slide : m_parsed.slides)
        slides << slide.source;
    const QStringList moving = slides.mid(first, length);
    for (int i = 0; i < length; ++i)
        slides.removeAt(first);
    const int destination = slot > last ? slot - length : slot;
    for (int i = 0; i < length; ++i)
        slides.insert(destination + i, moving[i]);
    const int offset = destination - first;
    replaceSlides(slides, m_selected + offset, m_anchor + offset);
}
void Deck::selectAt(int position) {
    for (int i = count() - 1; i >= 0; --i)
        if (position >= m_parsed.slides[i].start) {
            select(i);
            return;
        }
    // Front matter precedes every slide; keep the selection at the document's start.
    select(0);
}
int Deck::sourcePosition() const { return m_parsed.slides.value(m_selected).start; }
int Deck::sourceEndPosition() const { return m_parsed.slides.value(m_selected).end; }
void Deck::editSource(const QString &s) { apply(s, m_selected); }
void Deck::editSlide(const QString &s) {
    const auto range = m_parsed.slides.value(m_selected);
    QString body = withoutSlidePadding(s);
    if (!body.isEmpty()) {
        if (range.start > 0)
            body.prepend('\n');
        body += m_selected < count() - 1 ? "\n\n" : "\n";
    } else {
        body = "\n";
    }
    QString edited = m_source;
    edited.replace(range.start, range.end - range.start, body);
    // Qt can report the same text again when a selection or focus changes.
    // A no-op must not create an undo step or rerender the slide.
    if (edited == m_source)
        return;
    // Reparse only the edited slide. An unfinished fence must never extend this
    // editor's replacement range into the following slides on the next keystroke.
    const QString prefix = "Slide\n";
    auto fragment = parseDeck(prefix + body);
    auto parsed = m_parsed;
    const int shift = body.size() - (range.end - range.start);
    for (int i = m_selected + 1; i < parsed.slides.size(); ++i) {
        parsed.slides[i].start += shift;
        parsed.slides[i].end += shift;
    }
    parsed.slides.removeAt(m_selected);
    for (int i = 0; i < fragment.slides.size(); ++i) {
        auto slide = fragment.slides[i];
        const int start = qMax(0, slide.start - int(prefix.size()));
        const int end = slide.end - prefix.size();
        parsed.slides.insert(m_selected + i,
                             {body.mid(start, end - start), range.start + start, range.start + end});
    }
    apply(edited, m_selected, true, -1, &parsed);
}
void Deck::replaceSlides(const QStringList &slides, int selected, int anchor) {
    QString out = m_parsed.header;
    ParsedDeck parsed;
    parsed.header = m_parsed.header;
    for (int i = 0; i < slides.size(); ++i) {
        if (i)
            out += "---\n";
        const int start = out.size();
        const QString body = withoutSlidePadding(slides[i]);
        if (!body.isEmpty()) {
            if (!out.isEmpty())
                out += '\n';
            out += body + '\n';
        }
        if (i < slides.size() - 1 || body.isEmpty())
            out += '\n';
        parsed.slides.append({out.mid(start), start, int(out.size())});
    }
    apply(out, selected, true, anchor, &parsed);
}
void Deck::replaceHeader(const QString &header) {
    auto parsed = m_parsed;
    const int shift = header.size() - parsed.header.size();
    parsed.header = header;
    for (auto &slide : parsed.slides) {
        slide.start += shift;
        slide.end += shift;
    }
    apply(header + m_source.mid(m_parsed.header.size()), m_selected, true, -1, &parsed);
}
void Deck::moveSlide(int from, int to) {
    if (from < 0 || from >= count() || to < 0 || to >= count() || from == to)
        return;
    QStringList list;
    for (auto &s : m_parsed.slides)
        list << s.source;
    list.move(from, to);
    replaceSlides(list, to);
}
void Deck::addSlide() {
    QStringList list;
    for (auto &s : m_parsed.slides)
        list << s.source;
    const int next = selectionLast() + 1;
    list.insert(next, "\n\n");
    replaceSlides(list, next);
}
void Deck::duplicateSlide() {
    QStringList list;
    for (auto &s : m_parsed.slides)
        list << s.source;
    const int length = selectionCount(), next = selectionLast() + 1;
    const QStringList copies = list.mid(selectionFirst(), length);
    for (int i = 0; i < length; ++i)
        list.insert(next + i, copies[i]);
    replaceSlides(list, m_selected + length, m_anchor + length);
}
void Deck::deleteSlide() {
    QStringList list;
    for (auto &s : m_parsed.slides)
        list << s.source;
    const int first = selectionFirst();
    for (int i = 0; i < selectionCount(); ++i)
        list.removeAt(first);
    if (list.isEmpty())
        list << "\n";
    replaceSlides(list, qMin(first, int(list.size()) - 1));
}
void Deck::undo() {
    if (m_undo.isEmpty())
        return;
    auto state = m_undo.takeLast();
    m_redo.append({m_source, m_selected, m_anchor, m_parsed});
    apply(state.source, state.selected, false, state.anchor, &state.parsed);
}
void Deck::redo() {
    if (m_redo.isEmpty())
        return;
    auto state = m_redo.takeLast();
    m_undo.append({m_source, m_selected, m_anchor, m_parsed});
    apply(state.source, state.selected, false, state.anchor, &state.parsed);
}
// The desktop's colors as Omarchy keeps them; `theme: current` follows them as they change.
static QString desktopThemeColors() {
    const QString state =
        qEnvironmentVariable("XDG_STATE_HOME", QDir::homePath() + "/.local/state");
    for (const QString &folder :
         {state + "/omarchy/current/theme", QDir::homePath() + "/.config/omarchy/current/theme"})
        if (QFileInfo::exists(folder + "/colors.toml"))
            return folder + "/colors.toml";
    return {};
}
void Deck::discoverThemes() {
    m_themes.clear();
    if (const QString desktop = desktopThemeColors(); !desktop.isEmpty())
        m_themes["current"] = desktop;
    QString root = qEnvironmentVariable("OMARCHY_PATH", QDir::homePath() + "/.local/share/omarchy");
    QStringList roots{root + "/themes", QDir::homePath() + "/omarchy/themes",
                      QDir::homePath() + "/.config/omarchy/themes"};
    for (auto &r : roots)
        for (auto &name : QDir(r).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            QString path = r + "/" + name + "/colors.toml";
            if (QFile::exists(path))
                m_themes[name] = path;
        }
}
qint64 Deck::totalBytes() const {
    const QString base = baseDir();
    if (m_totalBytes >= 0 && m_sizeSource == m_source && m_sizeBase == base &&
        m_sizeClock.isValid() && m_sizeClock.elapsed() < 1000)
        return m_totalBytes;
    QStringList paths;
    for (const auto &slide : m_parsed.slides) {
        const auto media = parseMedia(slide.source, base);
        for (const auto &path : {media.path, media.poster})
            if (!path.isEmpty())
                paths << path;
    }
    paths.removeDuplicates();
    paths.sort();
    if (paths != m_sizeFiles || !m_sizeClock.isValid() || m_sizeClock.elapsed() >= 1000) {
        m_assetBytes = 0;
        QSet<QString> files;
        for (const auto &path : paths) {
            const QFileInfo file(path);
            const auto identity = file.canonicalFilePath();
            if (file.isFile() && !files.contains(identity)) {
                files.insert(identity);
                m_assetBytes += file.size();
            }
        }
        m_sizeFiles = paths;
        m_sizeClock.start();
    }
    const qint64 bytes = m_source.toUtf8().size() + m_assetBytes;
    m_sizeSource = m_source;
    m_sizeBase = base;
    m_totalBytes = bytes;
    return bytes;
}
QString Deck::sizeLabel() const {
    return QLocale().formattedDataSize(totalBytes(), 0, QLocale::DataSizeSIFormat);
}
QStringList Deck::fontNames() const { return QFontDatabase::families(); }
QStringList Deck::googleFonts(const QString &query) const {
    if (fonts::catalog(false).isEmpty())
        return {};
    // From the list already here: the window never waits on the network.
    return fonts::search(query, 80, false);
}
void Deck::loadGoogleFonts() {
    if (!fonts::catalog(false).isEmpty() || m_loadingCatalog || !fonts::downloadsAllowed()) {
        emit googleFontsReady();
        return;
    }
    m_loadingCatalog = true;
    auto *watcher = new QFutureWatcher<void>(this);
    connect(watcher, &QFutureWatcher<void>::finished, this, [this, watcher] {
        watcher->deleteLater();
        m_loadingCatalog = false;
        emit googleFontsReady();
    });
    watcher->setFuture(QtConcurrent::run([] { fonts::catalog(true); }));
}
QString Deck::fontName() const { return palette()["font"].toString(); }
void Deck::chooseFont(const QString &family) {
    // An installed family, or one from Google Fonts, which downloads once it is named.
    bool google = false;
    for (const auto &entry : fonts::catalog(false))
        google = google || entry.name == family;
    if ((!fontNames().contains(family) && !google) || family == fontName())
        return;
    const QString header = setScalar(m_parsed.header, "font", family);
    replaceHeader(header);
}
QStringList Deck::themeNames() const { return m_themes.keys(); }
QVariantList Deck::themeChoices() const {
    // The desktop's theme first, then the rest; each with the colors a swatch shows.
    QStringList names = m_themes.keys();
    if (names.removeAll("current"))
        names.prepend("current");
    const QString chosen = scalar(m_parsed.header, "theme");
    static const QRegularExpression entry("^([a-z_]+)\\s*=\\s*[\"'](#[0-9a-fA-F]{6})[\"']",
                                          QRegularExpression::MultilineOption);
    QVariantList list;
    for (const QString &name : names) {
        QFile file(m_themes.value(name));
        QVariantMap colors{
            {"background", "#1a1b26"}, {"foreground", "#c0caf5"}, {"accent", "#7aa2f7"}};
        if (file.open(QIODevice::ReadOnly))
            for (auto it = entry.globalMatch(QString::fromUtf8(file.readAll())); it.hasNext();) {
                const auto m = it.next();
                if (colors.contains(m.captured(1)))
                    colors[m.captured(1)] = m.captured(2);
            }
        colors["name"] = name;
        colors["label"] = name == "current" ? "Desktop theme" : name;
        colors["current"] = name == chosen;
        list << colors;
    }
    return list;
}
QString Deck::themeName() const { return scalar(m_parsed.header, "theme", "tokyo-night"); }
// What the palette's template depends on: the file found, or which places now have one. It
// stats the disk, so it is recomputed at most a few times a second unless forced.
QString Deck::templateStamp(bool force) const {
    const QString name = scalar(m_parsed.header, "template");
    QMutexLocker lock(&m_stampMutex);
    const bool desktop = m_followsDesktop || scalar(m_parsed.header, "theme") == "current";
    if (name.isEmpty() && !desktop)
        return {};
    const QString key = name + '|' + baseDir() + (desktop ? "|desktop" : "");
    if (!force && m_stampKey == key && m_stampClock.isValid() && m_stampClock.elapsed() < 250)
        return m_stampValue;
    QString stamp = key;
    QStringList files = templateCandidates(name, baseDir()) + m_templateWatched;
    if (desktop)
        files << m_themes.value("current");
    for (const QString &path : files) {
        const QFileInfo info(path);
        // A link that comes to point elsewhere, as the desktop's theme does, changes the stamp too.
        stamp += '|' + path + ':' +
                 (info.exists() ? info.canonicalFilePath() + ':' +
                                      QString::number(info.lastModified().toMSecsSinceEpoch()) +
                                      ':' + QString::number(info.size())
                                : QString("-"));
    }
    m_stampKey = key;
    m_stampValue = stamp;
    m_stampClock.start();
    return stamp;
}
QStringList Deck::requestedFonts() const {
    const QString key = m_path + '|' + QString::number(m_revision) + '|' + m_templateHeader + '|' +
                        QString::number(qHash(m_templateText));
    if (key != m_requestedKey) {
        m_requested =
            fonts::requested({m_parsed.header, m_templateHeader}, {m_source, m_templateText});
        m_requestedKey = key;
    }
    return m_requested;
}
QStringList Deck::missingFonts() const {
    palette(); // Loads fonts/ folders, the template and earlier downloads.
    QStringList missing;
    for (const QString &family : requestedFonts())
        if (!fonts::available(family))
            missing << family;
    return missing;
}
QStringList Deck::fetchFonts() {
    QStringList problems;
    for (const QString &family : missingFonts()) {
        QString name;
        const QString error = fonts::download(family, &name);
        if (!error.isEmpty())
            problems << "Font " + family + ": " + error;
        else
            fprintf(stderr, "Fetched %s from Google Fonts\n", qPrintable(name));
        m_fontAttempts.insert(family);
    }
    return problems;
}
void Deck::fetchFontsLater() {
    if (!m_fontDownloads || m_fetchingFonts || !fonts::downloadsAllowed())
        return;
    QStringList wanted;
    for (const QString &family : missingFonts())
        if (!m_fontAttempts.contains(family))
            wanted << family;
    if (wanted.isEmpty())
        return;
    for (const QString &family : wanted)
        m_fontAttempts.insert(family);
    m_fetchingFonts = true;
    setStatus("Downloading " + wanted.join(", ") + " from Google Fonts…");
    // Each family downloads on a worker; fonts load and slides repaint back here.
    auto *watcher = new QFutureWatcher<QStringList>(this);
    connect(watcher, &QFutureWatcher<QStringList>::finished, this, [this, watcher, wanted] {
        const QStringList errors = watcher->result();
        watcher->deleteLater();
        m_fetchingFonts = false;
        m_paletteCache.clear();
        m_requestedKey.clear();
        palette();
        ++m_revision;
        emit fontsChanged();
        notifyChanged();
        setStatus(errors.isEmpty() ? "Added " + wanted.join(", ") + " from Google Fonts"
                                   : errors.join("; "));
        fetchFontsLater(); // Anything named while this was downloading.
    });
    watcher->setFuture(QtConcurrent::run([wanted] {
        QStringList errors;
        for (const QString &family : wanted)
            if (const QString error = fonts::download(family); !error.isEmpty())
                errors << "Font " + family + ": " + error;
        return errors;
    }));
}
void Deck::enableFontDownloads() {
    m_fontDownloads = true;
    auto *timer = new QTimer(this);
    timer->setSingleShot(true);
    timer->setInterval(600);
    connect(this, &Deck::changed, timer, qOverload<>(&QTimer::start));
    connect(timer, &QTimer::timeout, this, &Deck::fetchFontsLater);
    timer->start();
}
QVariantMap Deck::palette() const {
    // Fonts downloaded earlier load whenever the presentation names them; the palette notes
    // how many fonts have loaded so text laid out with a fallback is laid out again.
    fonts::loadDownloaded(requestedFonts());
    if (!m_paletteCache.isEmpty() && m_paletteHeader == m_parsed.header &&
        m_paletteDefinitions == m_parsed.definitions && m_paletteStamp == templateStamp() &&
        m_paletteEpoch == fonts::epoch() && remembers(m_paletteCache))
        return m_paletteCache;
    QVariantMap colors{
        {"background", "#1a1b26"}, {"foreground", "#c0caf5"}, {"accent", "#7aa2f7"},
        {"green", "#9ece6a"},      {"red", "#f7768e"},        {"yellow", "#e0af68"},
        {"magenta", "#bb9af7"},    {"cyan", "#7dcfff"},       {"dark_foreground", "#787c99"}};
    // A template brings its own colors, fonts and components; the presentation's
    // front matter still wins over it, as it wins over the theme.
    const TemplatePack pack = loadTemplate(scalar(m_parsed.header, "template"), baseDir(), m_path);
    m_templatePath = pack.path;
    // A template that names a theme keeps it, unless the presentation names its own.
    QString theme = scalar(m_parsed.header, "theme");
    if (theme.isEmpty())
        theme = pack.path.isEmpty() ? themeName() : pack.theme;
    {
        QMutexLocker lock(&m_stampMutex);
        m_templateWatched = pack.watched;
        m_followsDesktop = theme == "current";
        m_stampKey.clear();
    }
    QVariantMap themeColors;
    for (const auto &[key, value] : readThemeColors(m_themes.value(theme)))
        themeColors[key] = value;
    static const QRegularExpression colorKey("^color_([a-z0-9_]+):",
                                             QRegularExpression::MultilineOption);
    auto colorsOf = [&](const QString &header) {
        for (auto keys = colorKey.globalMatch(header); keys.hasNext();) {
            const QString key = keys.next().captured(1);
            const QString v = scalar(header, "color_" + key);
            if (QColor(v).isValid())
                colors[key] = v;
        }
    };
    // A theme the presentation names recolors its template; one the template names doesn't.
    const bool ownTheme = !scalar(m_parsed.header, "theme").isEmpty();
    if (!ownTheme)
        colors.insert(themeColors);
    colorsOf(pack.header);
    if (ownTheme)
        colors.insert(themeColors);
    colorsOf(m_parsed.header);
    const QString fallbackFont = scalar(pack.header, "font", "JetBrains Mono");
    colors["font"] = scalar(m_parsed.header, "font", fallbackFont);
    // font_heading, and font_<name> aliases that components can name: font="display".
    // And the weights of type roles: heading_weight, title_weight, number_weight, eyebrow_weight.
    static const QRegularExpression fontKey("^(font_[a-z0-9_]+|[a-z]+_weight):",
                                            QRegularExpression::MultilineOption);
    for (const QString &header : {pack.header, m_parsed.header})
        for (auto keys = fontKey.globalMatch(header); keys.hasNext();) {
            const QString key = keys.next().captured(1);
            colors[key] = scalar(header, key);
        }
    for (const QString &key :
         {"radius", "frame", "margin", "chart_colors", "gradient_angle", "fit", "fit_max"}) {
        const QString value = scalar(m_parsed.header, key, scalar(pack.header, key));
        if (!value.isEmpty())
            colors[key] = value;
    }
    m_templateHeader = pack.header;
    // The presentation's own definitions come last, so they win over the template's.
    m_templateText = pack.definitions;
    if (!m_parsed.definitions.isEmpty())
        m_templateText += "\n\n" + m_parsed.definitions;
    if (!pack.path.isEmpty() || !m_parsed.definitions.isEmpty())
        colors["template_id"] = rememberTemplate(m_templateText);
    if (!pack.directories.isEmpty()) {
        colors["template_dirs"] = pack.directories.join('\n');
        for (const QString &directory : pack.directories)
            fonts::loadDirectory(directory + "/fonts");
    }
    if (!pack.error.isEmpty())
        colors["template_error"] = pack.error;
    // What the other templates within reach define, so a slide written for one of them
    // draws without what this template lacks instead of failing.
    colors["vocabulary_id"] = rememberVocabulary(templates::files(baseDir()));
    colors["title"] = title();
    fonts::loadDirectory(baseDir() + "/fonts");
    fonts::loadDownloaded(requestedFonts()); // The template may name fonts of its own.
    colors["font_epoch"] = fonts::epoch();
    m_paletteEpoch = fonts::epoch();
    m_paletteHeader = m_parsed.header;
    m_paletteDefinitions = m_parsed.definitions;
    m_paletteCache = colors;
    m_paletteStamp = templateStamp();
    // Held for as long as this presentation draws with them.
    const QVariantMap held{{"template_id", colors.value("template_id")},
                           {"vocabulary_id", colors.value("vocabulary_id")}};
    holdLook(held);
    releaseLook(m_heldLook);
    m_heldLook = held;
    return colors;
}
QVariantMap Deck::slidePalette(int index) const {
    QVariantMap colors = palette();
    // Page numbers only reach slides whose template asks for them, so moving slides
    // does not re-render every thumbnail.
    if (templateShowsPages(colors.value("template_id").toString())) {
        colors["page"] = index + 1;
        colors["pages"] = count();
    }
    return colors;
}
QColor Deck::background() const { return QColor(palette()["background"].toString()); }
QColor Deck::foreground() const { return QColor(palette()["foreground"].toString()); }
QColor Deck::accent() const { return QColor(palette()["accent"].toString()); }
void Deck::chooseTheme(const QString &name) {
    // The desktop's theme is followed rather than copied, so its colors stay out of the file.
    replaceHeader(
        themedHeader(m_parsed.header, name, name == "current" ? QString() : m_themes.value(name)));
}
// New media on a component slide joins its layout as a component; elsewhere it replaces
// the slide's picture or video.
static QString withAddedMedia(const QString &source, const QString &name) {
    if (!hasComponents(source))
        return withReplacedMedia(source, name);
    const bool video = QStringList{"mp4", "m4v", "mov", "webm", "mkv"}.contains(
        QFileInfo(name).suffix().toLower());
    QString escaped = name;
    escaped.replace('"', "\\\"");
    return source.trimmed() + "\n\n<" + (video ? "Video" : "Image") + " src=\"" + escaped +
           "\"/>\n";
}
QStringList Deck::mediaPositions() const { return ::mediaPositions(); }
QVariantMap Deck::media() const {
    const QString source = slideSource(), base = baseDir();
    // A template can move a component video, so its stamp is part of the key; and where
    // slides know their page, two that read alike may still play different videos.
    const QVariantMap colors = slidePalette(m_selected);
    const QString stamp = m_parsed.header + templateStamp() + QChar(0) +
                          colors.value("template_id").toString() + QChar(0) +
                          colors.value("page").toString() + '/' + colors.value("pages").toString();
    if (!m_mediaCache.isEmpty() && m_mediaSource == source && m_mediaBase == base &&
        m_mediaStamp == stamp)
        return m_mediaCache;
    m_mediaSource = source;
    m_mediaBase = base;
    m_mediaStamp = stamp;
    auto m = parseMedia(source, base, slidePalette(m_selected));
    if (m.video && m.layout == "components")
        m.box = componentMediaBox(source, base, slidePalette(m_selected));
    const bool title = !m.text.trimmed().isEmpty();
    static QCache<QString, bool> animations(1024);
    const QFileInfo file(m.path);
    const QString identity = m.path + ':' + QString::number(file.size()) + ':' +
                             QString::number(file.lastModified().toMSecsSinceEpoch());
    bool animated = false;
    if (!m.path.isEmpty() && !m.video) {
        if (const auto cached = animations.object(identity))
            animated = *cached;
        else {
            QImageReader reader(m.path);
            animated = reader.supportsAnimation() && reader.imageCount() > 1;
            animations.insert(identity, new bool(animated));
        }
    }
    m_mediaCache = {{"url", QUrl::fromLocalFile(m.path)},
                    {"video", m.video},
                    {"animated", animated},
                    {"span", m.span},
                    {"loop", m.loop},
                    {"muted", m.muted},
                    {"autoplay", m.autoplay},
                    {"title", title},
                    {"rect", mediaRect(m)},
                    {"background", m.background},
                    {"layout", m.layout},
                    {"overlay", m.overlay},
                    {"position", m.position},
                    {"size", m.size},
                    {"alignment", int(m.alignment)}};
    return m_mediaCache;
}
void Deck::watch() {
    if (!m_watcher.files().isEmpty())
        m_watcher.removePaths(m_watcher.files());
    if (!m_watcher.directories().isEmpty())
        m_watcher.removePaths(m_watcher.directories());
    if (m_path.isEmpty())
        return;
    if (QFile::exists(m_path))
        m_watcher.addPath(m_path);
    // The directory reveals a file that was replaced or recreated.
    m_watcher.addPath(QFileInfo(m_path).absolutePath());
    palette();
    // The templates it builds on, the files library links follow, the desktop's theme when
    // it follows it, and the folders they are in or may yet appear in.
    const QString base = baseDir();
    QStringList files = templateCandidates(scalar(m_parsed.header, "template"), base);
    {
        QMutexLocker lock(&m_stampMutex);
        files += m_templateWatched;
        if (m_followsDesktop && m_themes.contains("current"))
            files << m_themes.value("current");
    }
    for (const QString &file : QStringList(files))
        if (const QString canonical = QFileInfo(file).canonicalFilePath();
            !canonical.isEmpty() && canonical != file)
            files << canonical;
    QStringList paths;
    for (const QString &candidate : files) {
        if (candidate.startsWith(":/"))
            continue; // Built into Hype; it never changes.
        // Up to, not including, the presentation's folder (watched already), home, or the root.
        for (QString path = candidate; path != QDir::rootPath() && path != QDir::homePath() &&
                                       path != base && !base.startsWith(path + "/");
             path = QFileInfo(path).absolutePath())
            if (QFileInfo::exists(path) && !paths.contains(path))
                paths << path;
    }
    if (!paths.isEmpty())
        m_watcher.addPaths(paths);
    watchMedia();
}
// Watch the media folders, for files added or replaced, and each file in them, for writes in place.
void Deck::watchMedia() {
    const QStringList watched = m_mediaWatcher.files() + m_mediaWatcher.directories();
    QStringList paths;
    if (!m_path.isEmpty())
        for (const char *folder : {"images", "videos"}) {
            const QDir dir(QDir(baseDir()).filePath(folder));
            if (!dir.exists())
                continue;
            paths.append(dir.absolutePath());
            for (const QString &name : dir.entryList(QDir::Files))
                paths.append(dir.absoluteFilePath(name));
        }
    // The template's pictures too, which plain slides draw as components do. Those kept
    // deeper in its folders are watched where a slide names them.
    const QVariantMap colors = palette();
    for (const QString &folder :
         colors.value("template_dirs").toString().split('\n', Qt::SkipEmptyParts)) {
        const QDir dir(QDir(folder).filePath("images"));
        if (folder.startsWith(":/") || !dir.exists())
            continue; // Built into Hype, or without pictures.
        paths.append(dir.absolutePath());
        for (const QString &name : dir.entryList(QDir::Files))
            paths.append(dir.absoluteFilePath(name));
    }
    const QString base = baseDir();
    for (int i = 0; i < count(); ++i) {
        const QString source = slide(i);
        QStringList named;
        if (isComposedSlide(source, colors)) {
            named = componentAssets(source, base, slidePalette(i));
        } else {
            const Media media = parseMedia(source, base, colors);
            named = QStringList{media.path, media.poster};
            for (const GalleryItem &item : media.gallery)
                named << item.path;
        }
        for (const QString &path : std::as_const(named)) {
            if (path.isEmpty() || path.startsWith(":/") || !QFileInfo::exists(path))
                continue;
            for (const QString &watch : {QFileInfo(path).absolutePath(), path})
                if (!paths.contains(watch))
                    paths.append(watch);
        }
    }
    QStringList stale, added;
    for (const QString &path : watched)
        if (!paths.contains(path))
            stale.append(path);
    for (const QString &path : paths)
        if (!watched.contains(path))
            added.append(path);
    if (!stale.isEmpty())
        m_mediaWatcher.removePaths(stale);
    if (!added.isEmpty())
        m_mediaWatcher.addPaths(added);
}
// Every document change also refreshes the selected slide, after the document's own listeners.
void Deck::notifyChanged() {
    emit changed();
    emit selectionChanged();
    if (const QString font = fontName(); font != m_notifiedFont) {
        m_notifiedFont = font;
        emit fontChanged();
    }
}
QString Deck::dialogDirectory() const {
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "hype", "hype");
    const QString last = settings.value("files/lastDirectory").toString();
    if (!last.isEmpty() && QDir(last).exists())
        return last;
    if (!m_path.isEmpty() && QDir(baseDir()).exists())
        return baseDir();
    const QString documents = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    return !documents.isEmpty() && QDir(documents).exists() ? documents : QDir::homePath();
}
static void rememberPresentation(const QString &path) {
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "hype", "hype");
    settings.setValue("files/lastDirectory", QFileInfo(path).absolutePath());
    settings.setValue("files/lastPresentation", path);
}
bool Deck::reopenLastPresentation() {
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, "hype", "hype");
    const QString path =
        settings.value("files/lastRecoveryDocument", settings.value("files/lastPresentation"))
            .toString();
    if (path.isEmpty())
        return false;
    if (QFileInfo(path).isFile())
        return loadPath(path);
    if (!settings.contains("files/lastRecoveryDocument"))
        return false;
    // Keep the recovery identity even if Dropbox or another process removed the file.
    m_path = QFileInfo(path).absoluteFilePath();
    m_saved.clear();
    apply(QString(), 0, false);
    m_externalChange = true;
    notifyChanged();
    setStatus(tr("The last presentation is missing. Use Save As to recover it to a new file."));
    return false;
}
bool Deck::loadPath(const QString &path, bool remember) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        setStatus(f.errorString());
        return false;
    }
    QString s = QString::fromUtf8(f.readAll());
    m_path = QFileInfo(path).absoluteFilePath();
    apply(s, 0, false);
    m_saved = s;
    m_undo.clear();
    m_redo.clear();
    m_externalChange = false;
    watch();
    notifyChanged();
    setStatus(tr("Opened %1").arg(title()));
    if (remember)
        rememberPresentation(m_path);
    recoverDraft();
    if (!m_recoveryDirectory.isEmpty())
        checkpoint();
    return true;
}
bool Deck::validateStructure(const QString &operation) {
    const auto parsed = parseDeck(m_source);
    bool sameSlides = parsed.slides.size() == count();
    for (int i = 0; sameSlides && i < count(); ++i)
        sameSlides = parsed.slides[i].source == m_parsed.slides[i].source;
    if (!parsed.error.isEmpty() || !m_parsed.error.isEmpty() || !sameSlides) {
        const QString problem = !m_parsed.error.isEmpty() ? m_parsed.error :
                                !parsed.error.isEmpty() ? parsed.error : tr("Unfinished slide boundaries");
        setStatus((operation == "save"
                       ? tr("Cannot save: %1. Finish the Markdown first; your changes are still in the editor.")
                       : tr("Cannot export: %1. Finish the Markdown first; your changes are still in the editor."))
                      .arg(problem));
        return false;
    }
    return true;
}
bool Deck::savePath(const QString &path) {
    if (!validateStructure("save"))
        return false;
    if (QFileInfo(path).absoluteFilePath() == m_path && m_externalChange) {
        setStatus(tr("File changed on disk. Use Save As to keep both versions."));
        return false;
    }
    QByteArray previous;
    if (QFile::exists(path)) {
        QFile disk(path);
        if (!disk.open(QIODevice::ReadOnly)) {
            setStatus(tr("Cannot read the existing presentation: %1").arg(disk.errorString()));
            return false;
        }
        previous = disk.readAll();
        if (disk.error() != QFile::NoError) {
            setStatus(tr("Cannot read the existing presentation: %1").arg(disk.errorString()));
            return false;
        }
        if (QFileInfo(path).absoluteFilePath() == m_path && QString::fromUtf8(previous) != m_saved) {
            m_externalChange = true;
            setStatus(tr("File changed on disk. Save a copy or reopen."));
            return false;
        }
    }
    const QByteArray next = m_source.toUtf8();
    const QFileInfo target(path);
    const QString backupPrefix = target.fileName() + ".";
    QDir backups(target.absolutePath() + "/.hype-backups");
    if (!previous.isEmpty() && previous != next) {
        const QString stamp = QDateTime::currentDateTimeUtc().toString("yyyyMMdd-HHmmss-zzz");
        const QString hash = QString::fromLatin1(QCryptographicHash::hash(previous, QCryptographicHash::Sha256).toHex().left(16));
        QSaveFile backup(backups.filePath(backupPrefix + stamp + "-" + hash + ".bak"));
        if (!QDir().mkpath(backups.absolutePath()) || !backup.open(QIODevice::WriteOnly) ||
            backup.write(previous) != previous.size() || !backup.commit()) {
            setStatus(tr("Could not create a recovery backup. The saved presentation was left untouched."));
            return false;
        }
    }
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly) || f.write(next) != next.size() || !f.commit()) {
        setStatus(f.errorString());
        return false;
    }
    // Keep every saved version. Autosaving must not age the last good deck out
    // of a small rolling backup window.
    if (QFileInfo(path).absoluteFilePath() != m_path)
        retireDraft();
    m_path = QFileInfo(path).absoluteFilePath();
    m_saved = m_source;
    m_externalChange = false;
    watch();
    notifyChanged();
    setStatus(tr("Saved"));
    rememberPresentation(m_path);
    if (!m_recoveryDirectory.isEmpty())
        checkpoint();
    return true;
}
bool Deck::confirmDiscard() {
    if (!m_recoveryDirectory.isEmpty())
        return flushAutosave();
    if (!dirty())
        return true;
    setStatus(tr("Save this presentation before opening another one."));
    return false;
}
void Deck::openDialog() {
    if (!confirmDiscard())
        return;
    QString error;
    const QString p = FileDialog::choose(false, dialogDirectory(), "Markdown", {"*.md"}, &error);
    if (!error.isEmpty()) setStatus(error);
    if (!p.isEmpty() && loadPath(p))
        emit opened(true);
}
void Deck::save() {
    if (!m_recoveryDirectory.isEmpty() && !checkpoint())
        return;
    if (m_path.isEmpty())
        saveAs();
    else
        savePath(m_path);
}
void Deck::saveAs() {
    QString error;
    const QString p = FileDialog::choose(true,
        QDir(dialogDirectory())
            .filePath(m_path.isEmpty() ? "presentation.md" : QFileInfo(m_path).fileName()),
        "Markdown", {"*.md"}, &error);
    if (!error.isEmpty()) setStatus(error);
    if (p.isEmpty())
        return;
    saveCopyPath(p);
}
bool Deck::saveCopyPath(const QString &path) {
    if (!validateStructure("save"))
        return false;
    if (m_path.isEmpty() || QFileInfo(path).absolutePath() == baseDir())
        return savePath(path);
    const QDir destination(QFileInfo(path).absolutePath());
    QTemporaryDir staging(destination.filePath(".hype-save-XXXXXX"));
    if (!staging.isValid()) {
        setStatus(tr("Could not prepare the presentation directory."));
        return false;
    }
    QList<QPair<QString, QString>> copies;
    // Check every collision before publishing anything; compare streams so a
    // large video never requires two whole-file buffers in the editor.
    const QString stagingPrefix = QDir(staging.path()).absolutePath() + '/';
    // Pictures and videos, and what the presentation is drawn with: its own fonts, and
    // the templates kept beside it.
    for (const QString &kind :
         {QString("images"), QString("videos"), QString("fonts"), QString("templates")}) {
        const QDir source(baseDir() + '/' + kind);
        // Copy the whole tree, hidden files included, since references may
        // point anywhere inside it. Poster caches are regenerated on demand.
        for (QDirIterator it(source.absolutePath(), QDir::Files | QDir::Hidden,
                             QDirIterator::Subdirectories);
             it.hasNext();) {
            const QString file = it.next();
            if (file.startsWith(stagingPrefix))
                continue;
            const QString name = source.relativeFilePath(file);
            if (kind == "images" && name.startsWith(".hype-poster-") && !name.contains('/'))
                continue;
            const QString relative = kind + '/' + name;
            const QString target = destination.filePath(relative);
            if (QFile::exists(target)) {
                QFile a(file), b(target);
                QCryptographicHash ah(QCryptographicHash::Sha256), bh(QCryptographicHash::Sha256);
                if (!a.open(QIODevice::ReadOnly) || !b.open(QIODevice::ReadOnly) ||
                    !ah.addData(&a) || !bh.addData(&b)) {
                    setStatus(tr("Could not read media while copying"));
                    return false;
                }
                if (ah.result() != bh.result()) {
                    setStatus(tr("Save As media collision: %1").arg(relative));
                    return false;
                }
            } else {
                const QString staged = staging.filePath(relative);
                QDir().mkpath(QFileInfo(staged).absolutePath());
                if (!QFile::copy(file, staged)) {
                    setStatus(tr("Could not copy %1").arg(relative));
                    return false;
                }
                copies.append({staged, target});
            }
        }
    }
    QStringList published, directories;
    auto rollback = [&] {
        for (const auto &file : published)
            QFile::remove(file);
        for (auto directory = directories.crbegin(); directory != directories.crend(); ++directory)
            QDir().rmdir(*directory);
    };
    for (const auto &copy : copies) {
        // Record every missing ancestor parent-first so rollback can remove
        // them child-first.
        QStringList missing;
        for (QString directory = QFileInfo(copy.second).absolutePath();
             !QFileInfo::exists(directory); directory = QFileInfo(directory).absolutePath())
            missing.prepend(directory);
        for (const auto &directory : missing) {
            if (!QDir().mkdir(directory)) {
                rollback();
                setStatus(tr("Could not create media directory"));
                return false;
            }
            directories << directory;
        }
        if (!QFile::rename(copy.first, copy.second)) {
            rollback();
            setStatus(tr("Could not publish copied media"));
            return false;
        }
        published << copy.second;
    }
    // Media outside images/ and videos/ is not copied, so refuse a copy that
    // would lose a reference the original resolves.
    for (int i = 0; i < count(); ++i) {
        const QStringList before = slideProblems(slide(i), baseDir());
        for (const QString &problem : slideProblems(slide(i), destination.absolutePath())) {
            if (!before.contains(problem)) {
                rollback();
                setStatus(tr("Save As could not copy media for slide %1: %2")
                              .arg(i + 1)
                              .arg(problem));
                return false;
            }
        }
    }
    if (savePath(path))
        return true;
    rollback();
    return false;
}

void Deck::newDeck() {
    if (!confirmDiscard())
        return;
    // The current theme may have been installed since Hype opened.
    discoverThemes();
    emit themesChanged();
    m_path.clear();
    m_saved.clear();
    m_externalChange = false;
    apply(starterSource(m_themes), 0);
    m_undo.clear();
    m_redo.clear();
    watch();
    notifyChanged();
    if (!m_recoveryDirectory.isEmpty()) {
        m_checkpointSource.clear();
        checkpoint();
    }
    emit opened(false);
}
void Deck::importDialog() {
    QString error;
    const QString p = FileDialog::choose(false, baseDir(), tr("Media"),
        {"*.png", "*.jpg", "*.jpeg", "*.webp", "*.gif", "*.svg",
         "*.mp4", "*.mov", "*.mkv", "*.webm", "*.m4v"}, &error);
    if (!error.isEmpty()) setStatus(error);
    if (!p.isEmpty())
        importMedia(QUrl::fromLocalFile(p));
}
bool Deck::importMedia(const QUrl &url, bool newSlide) {
    if (!url.isLocalFile()) {
        setStatus(tr("Choose a local image or video."));
        return false;
    }
    if (m_path.isEmpty()) {
        saveAs();
        if (m_path.isEmpty())
            return false;
    }
    QFileInfo info(url.toLocalFile());
    if (!info.isFile())
        return false;
    bool video = QStringList{"mp4", "mov", "mkv", "webm", "m4v"}.contains(info.suffix().toLower());
    if (!video && !QImageReader(info.absoluteFilePath()).canRead()) {
        setStatus(tr("Choose a supported image or video."));
        return false;
    }
    QString dir = baseDir() + (video ? "/videos" : "/images");
    QDir().mkpath(dir);
    QString name = info.fileName(), dest = dir + "/" + name;
    int suffix = 2;
    QFile input(info.absoluteFilePath());
    if (!input.open(QIODevice::ReadOnly)) {
        setStatus(input.errorString());
        return false;
    }
    QCryptographicHash inputHash(QCryptographicHash::Sha256);
    if (!inputHash.addData(&input)) {
        setStatus(input.errorString());
        return false;
    }
    const auto hash = inputHash.result();
    while (QFile::exists(dest)) {
        QFile old(dest);
        if (!old.open(QIODevice::ReadOnly)) {
            setStatus(tr("Cannot read existing media: %1").arg(name));
            return false;
        }
        QCryptographicHash oldHash(QCryptographicHash::Sha256);
        if (!oldHash.addData(&old)) {
            setStatus(old.errorString());
            return false;
        }
        if (oldHash.result() == hash)
            break;
        name = info.completeBaseName() + "-" + QString::number(suffix++) + "." + info.suffix();
        dest = dir + "/" + name;
    }
    if (!QFile::exists(dest) && !QFile::copy(info.absoluteFilePath(), dest)) {
        setStatus(tr("Could not import %1").arg(name));
        return false;
    }
    if (newSlide)
        addSlide();
    editSlide(withAddedMedia(slideSource(), name));
    setStatus(tr("Added %1").arg(name));
    return true;
}
bool Deck::pasteMedia() {
    if (m_compressingImage)
        return true;
    const QMimeData *clipboard = QGuiApplication::clipboard()->mimeData();
    if (!clipboard)
        return false;
    QString source, extension, suggested = "image";
    bool video = false;
    QImage image;
    QByteArray mediaData;
    // Prefer copied files to thumbnail image data supplied by file managers.
    for (const QUrl &url : clipboard->urls()) {
        if (!url.isLocalFile())
            continue;
        QFileInfo file(url.toLocalFile());
        const QString suffix = file.suffix().toLower();
        bool isVideo = QStringList{"mp4", "mov", "mkv", "webm", "m4v"}.contains(suffix);
        if (!file.isFile() || (!isVideo && !QImageReader(file.absoluteFilePath()).canRead()))
            continue;
        source = file.absoluteFilePath();
        extension = suffix;
        suggested = file.completeBaseName();
        video = isVideo;
        break;
    }
    if (source.isEmpty()) {
        const QMap<QString, QString> formats{{"video/mp4", "mp4"},
                                             {"video/webm", "webm"},
                                             {"video/quicktime", "mov"},
                                             {"video/x-matroska", "mkv"}};
        for (auto it = formats.cbegin(); it != formats.cend(); ++it) {
            if (!clipboard->hasFormat(it.key()))
                continue;
            mediaData = clipboard->data(it.key());
            if (mediaData.isEmpty())
                continue;
            video = true;
            extension = it.value();
            suggested = "video";
            break;
        }
        if (!video) {
            image = QGuiApplication::clipboard()->image();
            if (image.isNull())
                return false;
            extension = "png";
        }
    }
    if (m_path.isEmpty()) {
        saveAs();
        if (m_path.isEmpty())
            return true;
    }
    m_paste = {source, extension, m_path, m_source, mediaData, video, m_selected};
    QImageReader reader(source);
    const bool compress = !video && (source.isEmpty() ||
        (!(reader.supportsAnimation() && reader.imageCount() != 1) &&
         reader.format() != "svg" && reader.format() != "svgz"));
    if (!compress) {
        emit pasteRequested(suggested, extension, video);
        return true;
    }
    const auto media = parseMedia(withReplacedMedia(slideSource(), "paste.png"), baseDir());
    const auto generation = ++m_pasteGeneration;
    m_compressingImage = true;
    emit compressingImageChanged();
    using Result = std::pair<PendingPaste, QString>;
    auto *watcher = new QFutureWatcher<Result>(this);
    connect(watcher, &QFutureWatcher<Result>::finished, this, [this, watcher, generation, suggested] {
        auto result = watcher->result();
        watcher->deleteLater();
        if (generation != m_pasteGeneration)
            return; // Cancelled work must not reopen the naming dialog.
        m_compressingImage = false;
        emit compressingImageChanged();
        if (!result.second.isEmpty()) {
            m_paste = {};
            setStatus(result.second);
            return;
        }
        if (m_path != result.first.path || m_source != result.first.document ||
            m_selected != result.first.selected) {
            m_paste = {};
            setStatus(tr("The slide changed. Paste the image again."));
            return;
        }
        m_paste = std::move(result.first);
        emit pasteRequested(suggested, m_paste.extension, false);
    });
    // Clipboard access stays on the UI thread; decoding, scaling and both lossless
    // encoders work on an independent snapshot without touching the document.
    // Keep enough detail if the image is enlarged or switched back to Fit later.
    watcher->setFuture(QtConcurrent::run([pending = m_paste, image, span = media.span]() mutable -> Result {
        const QSize canvas(3840, 2160);
        QSize original;
        if (!pending.source.isEmpty()) {
            QImageReader reader(pending.source);
            original = reader.size();
            if (reader.transformation() & QImageIOHandler::TransformationRotate90)
                original.transpose();
            image = readSizedImage(pending.source, canvas, span);
        } else {
            original = image.size();
            const QSize target = imageSizeForCanvas(original, canvas, span);
            if (target != original)
                image = image.scaled(target, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        }
        if (image.isNull())
            return {{}, tr("Could not read the pasted image.")};
        QString optimizedExtension;
        QByteArray encoded = compressedImage(image, &optimizedExtension);
        if (encoded.isEmpty())
            return {{}, tr("Could not compress the pasted image.")};
        // Keep an already-small JPEG/WebP when it beats the lossless rewrite.
        if (pending.source.isEmpty() || image.size() != original ||
            encoded.size() < QFileInfo(pending.source).size()) {
            pending.source.clear();
            pending.extension = optimizedExtension;
            pending.data = std::move(encoded);
        }
        return {std::move(pending), {}};
    }));
    return true;
}
void Deck::cancelPaste() {
    ++m_pasteGeneration;
    m_paste = {};
    if (m_compressingImage) {
        m_compressingImage = false;
        emit compressingImageChanged();
    }
}
QString Deck::savePastedMedia(const QString &value) {
    if (m_compressingImage)
        return tr("The image is still being compressed.");
    if (m_paste.extension.isEmpty())
        return tr("Paste an image or video first.");
    if (m_path != m_paste.path || m_source != m_paste.document || m_selected != m_paste.selected)
        return tr("The slide changed. Cancel and paste again.");
    QString stem = value.trimmed();
    if (stem.endsWith("." + m_paste.extension, Qt::CaseInsensitive))
        stem.chop(m_paste.extension.size() + 1);
    if (stem.isEmpty() || stem == "." || stem == ".." ||
        stem.contains(QRegularExpression(R"([/\\<>\x00-\x1f])")))
        return tr("Use a filename without folders or special characters.");
    const QString name = stem + "." + m_paste.extension;
    const QString directory = QDir(baseDir()).filePath(m_paste.video ? "videos" : "images");
    const QString destination = QDir(directory).filePath(name);
    if (QFile::exists(destination))
        return tr("%1 already exists. Choose another name.").arg(name);
    if (!QDir().mkpath(directory))
        return tr("Could not create %1").arg(directory);
    bool saved = false;
    if (!m_paste.source.isEmpty())
        saved = QFile::copy(m_paste.source, destination);
    else {
        QFile output(destination);
        if (output.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
            saved = output.write(m_paste.data) == m_paste.data.size();
            saved = output.flush() && saved;
            output.close();
            if (!saved)
                output.remove();
        }
    }
    if (!saved)
        return tr("Could not save %1").arg(name);
    cancelPaste();
    editSlide(withAddedMedia(slideSource(), name));
    setStatus(tr("Added %1").arg(name));
    return {};
}
// Everything the thumbnail provider needs to draw a slide, including when its pictures last
// changed.
static QString encodeRender(const QString &source, const QString &base, const QVariantMap &colors) {
    QByteArray bytes;
    QDataStream stream(&bytes, QIODevice::WriteOnly);
    // A slide with problems shows them on a banner, in the window's language.
    stream << source << base << colors << translationGeneration();
    auto media = parseMedia(source, base, colors);
    QStringList files{media.path, media.poster};
    for (const GalleryItem &item : media.gallery)
        files << item.path;
    if (isComposedSlide(source, colors))
        files += componentAssets(source, base, colors);
    for (const QString &path : files) {
        QFileInfo file(path);
        stream << file.lastModified().toMSecsSinceEpoch() << file.size();
    }
    return QString::fromLatin1(
        bytes.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
}
QString Deck::renderId(int index) const {
    auto &cached = m_renderIds[index];
    const QString source = slide(index), base = baseDir();
    const auto colors = slidePalette(index);
    if (cached.source == source && cached.base == base && cached.palette == colors &&
        cached.clock.isValid() && cached.clock.elapsed() < 1000)
        return cached.id;
    cached.source = source;
    cached.base = base;
    cached.palette = colors;
    cached.clock.start();
    cached.id = encodeRender(source, base, colors);
    return cached.id;
}
QString Deck::templateName() const { return scalar(m_parsed.header, "template"); }
QVariantList Deck::templates() const {
    QVariantList list;
    const QString current = templateName();
    for (const auto &entry : templates::available(baseDir()))
        list << QVariantMap{{"name", entry.name},
                            {"title", entry.title},
                            {"where", entry.where},
                            {"linked", entry.linked},
                            {"path", entry.path},
                            {"slides", entry.slides},
                            {"components", entry.components},
                            {"current", entry.name == current},
                            {"preview", templatePreview(entry.path, entry.title)}};
    return list;
}
// How a presentation built on the template looks: its first slide, or a plain one when it has none.
QString Deck::templatePreview(const QString &path, const QString &title) const {
    const QFileInfo info(path);
    const QString stamp = info.canonicalFilePath() + ':' +
                          QString::number(info.lastModified().toMSecsSinceEpoch()) + ':' +
                          QString::number(info.size());
    if (const auto cached = m_templatePreviews.constFind(path);
        cached != m_templatePreviews.cend() && cached->first == stamp)
        return cached->second;
    const auto starters = templates::starterSlides(path);
    Deck sample(nullptr, m_exportProgram);
    sample.m_path =
        info.absolutePath() + "/.hype-preview.md"; // Pictures resolve from the template's folder.
    sample.editSource(
        "---\ntemplate: " +
        QString::fromUtf8(QJsonDocument(QJsonArray{path}).toJson(QJsonDocument::Compact))
            .mid(1)
            .chopped(1) +
        "\n---\n\n" +
        (starters.isEmpty() ? "# " + title + "\n\nYour next idea\n" : starters.first().source));
    const QVariantMap look = sample.slidePalette(0);
    const QString id = encodeRender(sample.slide(0), sample.baseDir(), look);
    m_templatePreviews[path] = {stamp, id};
    // The window draws the preview later, from its id alone: what it names is kept until
    // the preview is made again or this presentation closes.
    const QVariantMap held{{"template_id", look.value("template_id")},
                           {"vocabulary_id", look.value("vocabulary_id")}};
    holdLook(held);
    releaseLook(m_heldPreviews.value(path));
    m_heldPreviews[path] = held;
    return id;
}
void Deck::chooseTemplate(const QString &name) {
    // A template brings a whole look, so the theme, colors and font chosen before it go.
    QString header = m_parsed.header;
    header.remove(QRegularExpression("^(color_[a-z0-9_]+|theme|font|template):[^\\n]*\\n",
                                     QRegularExpression::MultilineOption));
    if (!name.isEmpty())
        header = setScalar(header, "template", name);
    if (header != m_parsed.header)
        replaceHeader(header);
}
QVariantList Deck::templateSlides() const {
    palette(); // Finds the template.
    QVariantList list;
    const auto starters = templates::starterSlides(m_templatePath);
    const QVariantMap colors = slidePalette(qMax(0, m_selected));
    // A library may hold a hundred slides; their previews name the slide, not its pictures' dates.
    for (int i = 0; i < starters.size(); ++i) {
        QByteArray bytes;
        QDataStream stream(&bytes, QIODevice::WriteOnly);
        stream << starters[i].source << baseDir() << colors;
        list << QVariantMap{
            {"index", i},
            {"label", starters[i].label},
            {"section", starters[i].section},
            {"preview", QString::fromLatin1(bytes.toBase64(QByteArray::Base64UrlEncoding |
                                                           QByteArray::OmitTrailingEquals))}};
    }
    return list;
}
void Deck::addTemplateSlide(int index) { addTemplateSlides({index}); }
void Deck::addTemplateSlides(const QVariantList &indices) {
    palette();
    const auto starters = templates::starterSlides(m_templatePath);
    QStringList added;
    for (const QVariant &index : indices)
        if (const int i = index.toInt(); i >= 0 && i < starters.size())
            added << starters[i].source;
    if (added.isEmpty())
        return;
    QStringList list;
    for (auto &s : m_parsed.slides)
        list << s.source;
    const int next = selectionLast() + 1;
    for (int i = 0; i < added.size(); ++i)
        list.insert(next + i, added[i]);
    replaceSlides(list, next);
}
QString Deck::suggestedTemplateName() const {
    return m_path.isEmpty() ? QString() : templates::suggestedName(m_path);
}
QString Deck::saveAsTemplate(const QString &name, bool copy, bool replace) {
    if (m_path.isEmpty())
        return "Save the presentation first, so the template has a file to follow.";
    if (dirty() && !savePath(m_path))
        return m_status;
    QString saved;
    if (const QString error = templates::save(m_path, name, copy, replace, &saved);
        !error.isEmpty())
        return error;
    setStatus("Saved as the template " + QFileInfo(saved).fileName());
    return {};
}
void Deck::matchImageBackground(bool enabled) {
    setMediaBackground(enabled ? "auto" : "theme");
}
void Deck::setMediaBackground(const QString &mode) {
    if (!QStringList{"auto", "theme", "blur", "white", "black"}.contains(mode))
        return;
    auto media = parseMedia(slideSource(), baseDir());
    // Component slides place their pictures and video themselves.
    if (media.file.isEmpty() || media.layout == "components")
        return;
    // A background only shows around fitted media, so choosing one stops the media spanning.
    const bool fittedBackground = mode == "blur" || mode == "white" || mode == "black" ||
                                  (media.video && mode == "auto");
    // Backgrounds belong to full layouts, so choosing one unplaces the image.
    QStringList remove{"background", "position", "size"}, add{"background=" + mode};
    if (fittedBackground) {
        remove << "span" << "fit";
        add.prepend("fit");
    }
    editSlide(withMediaDirectives(slideSource(), remove, add));
}
void Deck::setMediaMode(const QString &mode) {
    if (parseMedia(slideSource(), baseDir()).layout == "components")
        return;
    if (mode == "title" || mode == "overlay" || mode == "split" || mode == "caption" ||
        mode == "caption-right") {
        editSlide(withMediaDirectives(slideSource(), {"layout"}, {"layout=" + mode}));
        return;
    }
    if (!QStringList{"fit", "span"}.contains(mode))
        return;
    editSlide(withMediaDirectives(slideSource(), {"fit", "span", "position", "size"}, {mode}));
}
void Deck::setMediaPosition(const QString &position) {
    if (!mediaPositions().contains(position))
        return;
    const auto media = parseMedia(slideSource(), baseDir());
    if (media.file.isEmpty() || media.video)
        return;
    // Placing replaces the full layout; a new placement starts at the default size.
    const QString size = QString("size=%1%").arg(media.placed() ? media.size : defaultPlacedSize);
    editSlide(withMediaDirectives(
        slideSource(), {"fit", "span", "background", "overlay", "layout", "position", "size"},
        {"position=" + position, size}));
}
void Deck::setMediaSize(double percent) {
    const auto media = parseMedia(slideSource(), baseDir());
    if (!media.placed() || percent < 1 || percent > 100)
        return;
    editSlide(withMediaDirectives(slideSource(), {"size"}, {QString("size=%1%").arg(percent)}));
}
void Deck::exportDialog(const QString &format) {
    if (m_exporting)
        return;
    QString error;
    const QString p = FileDialog::choose(
        true,
        baseDir() + "/" + QString(title()).replace(QRegularExpression(R"([/\\\x00-\x1f])"), "-") +
            "." + format,
        format.toUpper(), {"*." + format}, &error);
    if (!error.isEmpty()) setStatus(error);
    if (p.isEmpty())
        return;
    startExport(format, p);
}
static void stopExport(QProcess *process) {
    if (process && process->processId() > 0) {
        // Include any FFmpeg child processes in cancellation.
        ::kill(-process->processId(), SIGKILL);
        process->kill();
    }
}
Deck::~Deck() {
    releaseLook(m_heldLook);
    for (const QVariantMap &held : std::as_const(m_heldPreviews))
        releaseLook(held);
    if (m_exportProcess) {
        disconnect(m_exportProcess, nullptr, this, nullptr);
        if (m_exportProcess->state() == QProcess::Starting)
            m_exportProcess->waitForStarted(1000);
        stopExport(m_exportProcess);
        m_exportProcess->waitForFinished(1000);
    }
}
void Deck::cancelExport() {
    if (!m_exporting) return;
    m_exportCancelled = true;
    stopExport(m_exportProcess);
}
bool Deck::loadExportSnapshot(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        setStatus(file.errorString());
        return false;
    }
    const auto snapshot = QJsonDocument::fromJson(file.readAll()).object();
    if (!snapshot["source"].isString() || !snapshot["path"].isString()) {
        setStatus(tr("Invalid export snapshot."));
        return false;
    }
    m_path = snapshot["path"].toString();
    m_source = snapshot["source"].toString();
    m_parsed = parseDeck(m_source);
    m_paletteHeader = m_parsed.header;
    m_paletteDefinitions = m_parsed.definitions;
    m_paletteCache = snapshot["palette"].toObject().toVariantMap();
    m_templatePath = snapshot["template"].toString();
    rememberTemplate(snapshot["template_text"].toString());
    restoreVocabulary(m_paletteCache.value("vocabulary_id").toString(),
                      snapshot["vocabulary"].toObject());
    m_paletteStamp = templateStamp(true);
    fonts::loadDirectory(baseDir() + "/fonts");
    for (const QString &directory :
         m_paletteCache.value("template_dirs").toString().split('\n', Qt::SkipEmptyParts))
        fonts::loadDirectory(directory + "/fonts");
    QStringList families;
    for (const QJsonValue &family : snapshot["fonts"].toArray())
        families << family.toString();
    fonts::loadDownloaded(families);
    // Keep the snapshot's palette: the worker renders exactly what the editor showed.
    m_paletteEpoch = fonts::epoch();
    m_paletteCache["font_epoch"] = m_paletteEpoch;
    return validateStructure("export");
}
void Deck::startExport(const QString &format, const QString &path) {
    if (m_exporting || path.isEmpty() || !QStringList{"pdf", "pptx"}.contains(format))
        return;
    if (!validateStructure("export")) {
        m_exportFailed = true;
        m_exportStatus = m_status;
        emit exportChanged();
        emit exportFinished(false);
        return;
    }
    auto temporary = std::make_shared<QTemporaryDir>();
    const QString destination = QFileInfo(path).absoluteFilePath();
    auto staged = std::make_shared<QTemporaryDir>(QFileInfo(destination).absolutePath() + "/.hype-export-XXXXXX");
    QFile snapshot(temporary->filePath("presentation.json"));
    const QByteArray data =
        QJsonDocument(QJsonObject{{"source", m_source},
                                  {"path", m_path.isEmpty() ? baseDir() + "/Untitled.md" : m_path},
                                  {"palette", QJsonObject::fromVariantMap(palette())},
                                  {"template", m_templatePath},
                                  {"template_text", m_templateText},
                                  {"vocabulary",
                                   vocabularyWords(palette().value("vocabulary_id").toString())},
                                  {"fonts", QJsonArray::fromStringList(requestedFonts())}})
            .toJson();
    if (!temporary->isValid() || !staged->isValid() || !snapshot.open(QIODevice::WriteOnly) || snapshot.write(data) != data.size()) {
        m_exportFailed = true;
        m_exportStatus = tr("Could not prepare the export.");
        emit exportChanged();
        emit exportFinished(false);
        return;
    }
    snapshot.close();
    m_exporting = true;
    m_exportCancelled = false;
    m_exportFailed = false;
    m_exportProgress = 0;
    m_exportStatus = tr("Preparing %1 export…").arg(format.toUpper());
    emit exportChanged();
    auto *process = new QProcess(this);
    m_exportProcess = process;
    process->setUnixProcessParameters(QProcess::UnixProcessFlag::CreateNewSession);
    connect(process, &QProcess::started, this, [this, process] {
        if (m_exportCancelled) stopExport(process);
    });
    // A separate renderer keeps Qt painting, compression and video conversion
    // away from the editor. It reads an immutable snapshot, including unsaved edits.
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert("QT_QPA_PLATFORM", "offscreen");
    environment.insert("QT_QPA_PLATFORMTHEME", "generic");
    environment.insert("TMPDIR", temporary->path());
    process->setProcessEnvironment(environment);
    auto pending = std::make_shared<QByteArray>();
    auto failure = std::make_shared<QString>();
    auto diagnostics = std::make_shared<QByteArray>();
    auto readProgress = [this, process, pending, failure] {
        pending->append(process->readAllStandardOutput());
        int end;
        while ((end = pending->indexOf('\n')) >= 0) {
            const auto event = QJsonDocument::fromJson(pending->left(end)).object();
            pending->remove(0, end + 1);
            if (event.contains("error")) *failure = event["error"].toString();
            if (!event.contains("progress")) continue;
            m_exportProgress = qBound(0.0, event["progress"].toDouble(), 1.0);
            m_exportStatus = event["message"].toString();
            emit exportChanged();
        }
    };
    connect(process, &QProcess::readyReadStandardOutput, this, readProgress);
    connect(process, &QProcess::readyReadStandardError, this, [process, diagnostics] {
        *diagnostics = (*diagnostics + process->readAllStandardError()).right(8192);
    });
    auto completed = std::make_shared<bool>(false);
    auto finish = [this, process, temporary, staged, completed, destination](bool success, QString message) {
        if (*completed) return;
        *completed = true;
        success = success && !m_exportCancelled;
        if (success && ::rename(QFile::encodeName(staged->filePath("output")).constData(),
                                QFile::encodeName(destination).constData()) != 0) {
            success = false;
            message = tr("Could not save the export: %1").arg(QString::fromLocal8Bit(std::strerror(errno)));
        }
        m_exporting = false;
        m_exportProcess = nullptr;
        m_exportFailed = !success && !m_exportCancelled;
        if (success) m_exportProgress = 1;
        m_exportStatus = m_exportCancelled ? tr("Export cancelled") : success ? tr("Exported %1").arg(QFileInfo(destination).fileName()) : tr("Export failed: %1").arg(message);
        process->deleteLater();
        emit exportChanged();
        emit exportFinished(success);
    };
    connect(process, &QProcess::finished, this,
        [process, readProgress, finish, failure, diagnostics](int code, QProcess::ExitStatus exitStatus) {
            readProgress();
            const bool success = exitStatus == QProcess::NormalExit && code == 0;
            QString error = *failure;
            if (error.isEmpty()) error = QString::fromUtf8(*diagnostics + process->readAllStandardError()).trimmed();
            if (error.isEmpty()) error = tr("The export process stopped unexpectedly.");
            finish(success, error);
        });
    connect(process, &QProcess::errorOccurred, this, [process, finish](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) finish(false, process->errorString());
    });
    process->start(m_exportProgram, {"--export-snapshot", snapshot.fileName(), "--" + format,
                                    staged->filePath("output")});
}
bool Deck::exportPdf(const QString &path) {
    if (!validateStructure("export"))
        return false;
    for (int i = 0; i < count(); ++i) {
        auto errors = slideProblems(slide(i), baseDir(), slidePalette(i));
        if (!errors.isEmpty()) {
            setStatus(tr("Slide %1: %2").arg(i + 1).arg(errors.join("; ")));
            return false;
        }
    }
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        setStatus(file.errorString());
        return false;
    }
    {
        QPdfWriter writer(&file);
        writer.setPageSize(QPageSize(QSizeF(338.6667, 190.5), QPageSize::Millimeter));
        writer.setPageMargins(QMarginsF(0, 0, 0, 0));
        writer.setResolution(288); // 3840 × 2160 raster budget; text remains vector.
        writer.setTitle(title());
        // Pictures go in as high-quality JPEG. At 4K the loss is invisible, and the export
        // is three times faster and a fifth of the size of lossless PNG.
        QPainter painter(&writer);
        if (!painter.isActive()) {
            setStatus(tr("Could not initialize PDF painter"));
            return false;
        }
        for (int i = 0; i < count(); ++i) {
            emit exportAdvanced(double(i) / count(), tr("Exporting slide %1 of %2").arg(i + 1).arg(count()));
            if (i && !writer.newPage()) {
                setStatus(tr("Could not create PDF page"));
                return false;
            }
            paintSlide(&painter, QRectF(0, 0, writer.width(), writer.height()), slide(i), baseDir(),
                       slidePalette(i));
        }
        painter.end();
    }
    if (!file.commit()) {
        setStatus(file.errorString());
        return false;
    }
    setStatus(tr("Exported %1").arg(path));
    return true;
}
// Slides are opaque unless a custom background is translucent. Without an alpha
// channel, PNG encodes a third faster and the file is smaller.
static bool opaque(const QImage &image) {
    for (int y = 0; y < image.height(); ++y) {
        const auto *line = reinterpret_cast<const QRgb *>(image.constScanLine(y));
        for (int x = 0; x < image.width(); ++x)
            if (qAlpha(line[x]) != 255)
                return false;
    }
    return true;
}
bool Deck::renderImages(const QString &directory, int width, bool powerPoint,
                        const QByteArray &format, int quality) {
    if (!validateStructure("export"))
        return false;
    for (int i = 0; i < count(); ++i) {
        auto errors = slideProblems(slide(i), baseDir(), slidePalette(i));
        if (!errors.isEmpty()) {
            setStatus(tr("Slide %1: %2").arg(i + 1).arg(errors.join("; ")));
            return false;
        }
    }
    QDir().mkpath(directory);
    // PNG compression dominates export time. Paint and encode slides across the
    // cores, while this thread converts media and reports progress in slide order.
    // Each worker holds a full-size frame, so a few suffice.
    QThreadPool stills;
    // Each worker holds a 4K canvas, its opaque copy and the decoded source: about 200 MB.
    // A 4K video encode needs well over a gigabyte of its own. With room for both, convert
    // media while the slides render; on a small machine, render first and convert after,
    // so the two peaks never add up.
    bool converts = false;
    for (int i = 0; powerPoint && !converts && i < count(); ++i)
        converts = !parseMedia(slide(i), baseDir(), slidePalette(i)).path.isEmpty();
    const bool overlap = !converts || budget::availableBytes() < 0 || budget::availableBytes() > (6LL << 30);
    stills.setMaxThreadCount(budget::workers(200LL << 20, 16, overlap ? 0.4 : 0.6));
    std::atomic_bool stopped = false;
    const auto stop = qScopeGuard([&] {
        stopped = true;
        stills.waitForDone();
    });
    struct Still { QString name, warning; bool saved = false; };
    QList<QFuture<Still>> rendered;
    for (int i = 0; i < count(); ++i)
        rendered << QtConcurrent::run(
            &stills,
            [&stopped, source = slide(i), base = baseDir(), colors = slidePalette(i), width,
             directory, powerPoint, format, quality, i]() -> Still {
                if (stopped)
                    return {};
                QImage image(width, width * 9 / 16, QImage::Format_ARGB32_Premultiplied);
                image.fill(Qt::transparent);
                QPainter p(&image);
                Still still;
                paintSlide(&p, image.rect(), source, base, colors, &still.warning);
                p.end();
                // PowerPoint slides go in as high-quality JPEG, as PDF pictures do: at 4K the loss
                // is invisible, and the file is a fraction of the size. A slide with transparency
                // stays PNG, and so does every image a plain render hands back.
                const bool jpeg = powerPoint && opaque(image);
                still.name = QString("slide-%1.%2")
                                 .arg(i + 1, 3, 10, QChar('0'))
                                 .arg(jpeg ? "jpg" : QString::fromLatin1(format));
                const QString path = directory + "/" + still.name;
                // A render asked for in a smaller format: pictures on their way to a browser.
                if (!powerPoint && format != "png")
                    still.saved = savePicture(image, path, format, quality);
                else if (jpeg)
                    still.saved =
                        image.convertToFormat(QImage::Format_RGB32).save(path, "JPEG", 92);
                else
                    still.saved = opaque(image)
                                      ? image.convertToFormat(QImage::Format_RGB32).save(path)
                                      : image.save(path);
                return still;
            });
    if (!overlap) {
        const double portion = 0.8;
        while (!stills.waitForDone(100)) {
            const auto done = std::count_if(rendered.cbegin(), rendered.cend(), [](const auto &f) { return f.isFinished(); });
            emit exportAdvanced(portion * done / count(), tr("Exporting slide %1 of %2").arg(qMin<qsizetype>(count(), done + 1)).arg(count()));
        }
        // Return the workers' freed canvases to the system before the encoder starts.
        malloc_trim(0);
    }
    QJsonArray slides;
    QHash<QString, QString> convertedVideos;
    for (int i = 0; i < count(); ++i) {
        const double portion = powerPoint ? 0.8 : 1.0;
        // `message` names the slide as %1 and the slide count as %2.
        auto progress = [this, i, portion](double fraction, const QString &message) {
            emit exportAdvanced(portion * (i + fraction) / count(), message.arg(i + 1).arg(count()));
        };
        progress(0, tr("Exporting slide %1 of %2"));
        const Still still = rendered[i].result();
        const QString name = still.name, warning = still.warning;
        if (!still.saved) {
            setStatus(tr("Could not save rendered slide"));
            return false;
        }
        auto media = parseMedia(slide(i), baseDir(), slidePalette(i));
        QJsonObject entry{{"image", name}, {"warning", warning}};
        // Where the video sits, unless it fills the slide or takes the room a plain slide
        // gives it: a component layout puts it anywhere, and the title, split and caption
        // layouts each have a place of their own.
        static const QStringList placing{"title", "split", "caption", "caption-right"};
        const bool composed = media.video && media.layout == "components";
        if (composed || (media.video && !media.span && placing.contains(media.layout))) {
            const QRectF box = composed ? componentMediaBox(slide(i), baseDir(), slidePalette(i))
                                        : mediaRect(media);
            entry["box"] = QJsonArray{box.x(), box.y(), box.width(), box.height()};
        }
        if (media.video) {
            entry["video"] = media.path;
            if (powerPoint) {
                QString error;
                auto movie = convertedVideos.value(media.path);
                if (movie.isEmpty())
                    movie = preparePowerPointVideo(
                        media.path, QString("%1/video-%2.mp4").arg(directory).arg(i + 1), &error,
                        [&](double fraction) { progress(fraction, tr("Converting the video on slide %1 of %2")); });
                if (movie.isEmpty()) {
                    setStatus(tr("Slide %1: %2").arg(i + 1).arg(error));
                    return false;
                }
                convertedVideos.insert(media.path, movie);
                entry["video"] = movie;
            }
            entry["poster"] =
                media.poster.isEmpty() ? ensurePoster(media.path, baseDir()) : media.poster;
            entry["span"] = media.span;
            entry["title"] = !media.text.trimmed().isEmpty();
            entry["autoplay"] = media.autoplay;
            entry["loop"] = media.loop;
            entry["muted"] = media.muted;
        }
        if (powerPoint && !media.video && !media.path.isEmpty()) {
            QImageReader reader(media.path);
            if (reader.supportsAnimation() && reader.imageCount() > 1) {
                const QString movie = QString("animation-%1.mp4").arg(i + 1);
                int repeats = 1;
                QString error;
                progress(0, tr("Converting the animation on slide %1 of %2"));
                if (!exportAnimation(slide(i), baseDir(), slidePalette(i), directory + "/" + movie,
                                     width, &repeats, &error, [&](double fraction) {
                                         progress(fraction,
                                                  tr("Converting the animation on slide %1 of %2"));
                                     })) {
                    setStatus(tr("Slide %1: %2").arg(i + 1).arg(error));
                    return false;
                }
                // Composite the complete slide to preserve crop and alpha.
                entry["video"] = movie;
                entry["poster"] = name;
                entry["span"] = true;
                entry["autoplay"] = media.autoplay;
                entry["loop"] = repeats < 0;
                entry["repeatCount"] = repeats;
                entry["muted"] = true;
            }
        }
        const bool titleOverlay = media.layout == "title" &&
                                  (!media.text.trimmed().isEmpty() || media.overlay > 0);
        if (media.video && (media.span || composed || titleOverlay)) {
            QImage overlay(width, width * 9 / 16, QImage::Format_ARGB32_Premultiplied);
            overlay.fill(Qt::transparent);
            QPainter op(&overlay);
            if (titleOverlay && !media.span) {
                const auto scale = QTransform::fromScale(overlay.width() / 1920.0,
                                                         overlay.height() / 1080.0);
                op.setClipRect(scale.mapRect(mediaRect(media)));
            }
            paintSlide(&op, overlay.rect(), slide(i), baseDir(), slidePalette(i), nullptr, true);
            op.end();
            QString name = QString("overlay-%1.png").arg(i + 1);
            if (!overlay.save(directory + "/" + name)) {
                setStatus(tr("Could not save video overlay"));
                return false;
            }
            entry["overlay_image"] = name;
        }
        slides.append(entry);
    }
    QSaveFile manifest(directory + "/slides.json");
    const QByteArray json = QJsonDocument(QJsonObject{{"title", title()}, {"slides", slides}}).toJson();
    if (!manifest.open(QIODevice::WriteOnly) || manifest.write(json) != json.size() || !manifest.commit()) {
        setStatus(tr("Could not save slides.json: %1").arg(manifest.errorString()));
        return false;
    }
    return true;
}
bool Deck::exportPptx(const QString &path) {
    // Render beside the destination, not in /tmp: /tmp is usually RAM-backed, and a deck's
    // 4K slide images and converted videos would otherwise sit in memory until packaged.
    QTemporaryDir temp(QFileInfo(path).absoluteDir().filePath(".hype-render-XXXXXX"));
    if (!temp.isValid()) {
        setStatus(tr("Could not prepare the export: %1").arg(temp.errorString()));
        return false;
    }
    if (!renderImages(temp.path(), 3840, true))
        return false;
    QString error;
    emit exportAdvanced(0.8, tr("Packaging PowerPoint…"));
    if (!writePptx(temp.path() + "/slides.json", path, &error,
        [this](double fraction) { emit exportAdvanced(0.8 + 0.2 * fraction, tr("Packaging PowerPoint…")); })) {
        setStatus(tr("PowerPoint export failed: %1").arg(error));
        return false;
    }
    setStatus(tr("Exported %1").arg(path));
    return true;
}
