#include "tex.h"
#include <QCache>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QFontMetricsF>
#include <QJSEngine>
#include <QLoggingCategory>
#include <QMutex>
#include <QSaveFile>
#include <QStandardPaths>
#include <QThread>
#include <QWaitCondition>
#include <QXmlStreamReader>
#include <atomic>

namespace {
struct Converted {
    QString svg, error;
};
// MathJax measures text with a browser. Without one, Qt measures each \text, in ems.
class Fonts : public QObject {
    Q_OBJECT
  public:
    Q_INVOKABLE double width(const QString &text, const QString &family, bool bold, bool italic) const {
        QFont font(family);
        font.setPixelSize(1000);
        font.setBold(bold);
        font.setItalic(italic);
        return QFontMetricsF(font).horizontalAdvance(text) / 1000;
    }
};
// MathJax takes most of a second to load, so one copy serves every thread that draws slides.
// A QJSEngine belongs to the thread that made it, so it lives on a thread of its own, and
// callers hand it one formula at a time.
class MathJax {
  public:
    static MathJax &instance() {
        static MathJax mathJax;
        return mathJax;
    }
    void prepare() {
        QMutexLocker lock(&m_mutex);
        start();
    }
    Converted convert(const QString &tex, const QString &font) {
        QMutexLocker caller(&m_callers);
        QMutexLocker lock(&m_mutex);
        start();
        m_job = tex;
        m_jobFont = font;
        m_hasJob = true;
        m_hasResult = false;
        m_wake.wakeAll();
        while (!m_hasResult)
            m_done.wait(&m_mutex);
        return m_result;
    }
    ~MathJax() {
        if (!m_thread)
            return;
        {
            QMutexLocker lock(&m_mutex);
            m_stop = true;
            m_wake.wakeAll();
        }
        m_thread->wait();
        delete m_thread;
    }

  private:
    void start() {
        if (!m_thread) {
            m_thread = QThread::create([this] { run(); });
            m_thread->start();
        }
    }
    void run() {
        QJSEngine engine;
        Fonts fonts;
        QJSEngine::setObjectOwnership(&fonts, QJSEngine::CppOwnership);
        engine.globalObject().setProperty("hypeFonts", engine.newQObject(&fonts));
        QJSValue convert;
        QString loadError;
        QFile file(":/vendor/mathjax.js");
        if (file.open(QIODevice::ReadOnly)) {
            // The minified bundle refers to functions before their declarations, which is
            // valid JavaScript but makes Qt log hundreds of lint warnings as it compiles it.
            // Hype sets no other rules, and its QML doesn't need this lint at run time.
            QLoggingCategory::setFilterRules("qt.qml.usedbeforedeclared=false");
            const QJSValue loaded = engine.evaluate(QString::fromUtf8(file.readAll()), "mathjax.js");
            convert = engine.globalObject().property("hypeMath").property("hypeTexToSvg");
            if (loaded.isError() || !convert.isCallable())
                loadError = "MathJax didn't load: " + loaded.toString();
        } else {
            loadError = "MathJax is missing from this build";
        }
        QMutexLocker lock(&m_mutex);
        while (!m_stop) {
            if (!m_hasJob) {
                m_wake.wait(&m_mutex);
                continue;
            }
            const QString tex = m_job, font = m_jobFont;
            m_hasJob = false;
            lock.unlock();
            Converted result;
            if (!loadError.isEmpty()) {
                result.error = loadError;
            } else {
                const QJSValue value = convert.call({tex, font});
                if (value.isError())
                    result.error = value.toString();
                else if (value.property("error").isString())
                    result.error = value.property("error").toString();
                else
                    result.svg = value.property("svg").toString();
            }
            lock.relock();
            m_result = result;
            m_hasResult = true;
            m_done.wakeAll();
        }
    }
    QMutex m_callers, m_mutex;
    QWaitCondition m_wake, m_done;
    QThread *m_thread = nullptr;
    QString m_job, m_jobFont;
    Converted m_result;
    bool m_hasJob = false, m_hasResult = false, m_stop = false;
};

QMutex cacheMutex;
// Drawings under drawingKey, and each formula's mistake in any font under mistakeKey.
QCache<QString, Converted> memory(4 * 1024 * 1024);
std::atomic<int> conversions{0};
bool directoryChosen = false;
QString directory;

// The file a formula is kept in between runs: named for the formula, its font and this
// MathJax build, so a new build never shows what an old one drew.
QString cacheFile(const QString &key) {
    QMutexLocker lock(&cacheMutex);
    if (!directoryChosen) {
        directory = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + "/formulas";
        directoryChosen = true;
    }
    if (directory.isEmpty())
        return {};
    const QByteArray named = QByteArray(HYPE_MATHJAX_SHA1) + '\n' + key.toUtf8();
    return directory + '/' + QCryptographicHash::hash(named, QCryptographicHash::Sha1).toHex() + ".svg";
}
// Hype writes each file whole, but a file damaged later, even one that still starts like an
// SVG, is drawn again instead of hiding the formula.
bool wholeSvg(const QString &svg) {
    QXmlStreamReader xml(svg);
    while (!xml.atEnd())
        xml.readNext();
    return svg.startsWith("<svg") && !xml.hasError();
}
// A font can be any text, even empty, so the two kinds of key differ in their first character.
QString drawingKey(const QString &key) { return 'd' + key; }
QString mistakeKey(const QString &tex) { return 'm' + tex; }
void remember(const QString &key, const QString &tex, const Converted &converted) {
    QMutexLocker lock(&cacheMutex);
    memory.insert(drawingKey(key), new Converted(converted),
                  qMax(1, int((key.size() + converted.svg.size() + converted.error.size()) * 2)));
    memory.insert(mistakeKey(tex), new Converted{{}, converted.error},
                  qMax(1, int((tex.size() + converted.error.size()) * 2)));
}
}

QString texToSvg(const QString &tex, QString *error, const QString &font) {
    const QString key = font + '\n' + tex;
    {
        QMutexLocker lock(&cacheMutex);
        if (const auto hit = memory.object(drawingKey(key))) {
            *error = hit->error;
            return hit->svg;
        }
    }
    const QString path = cacheFile(key);
    if (!path.isEmpty()) {
        QFile file(path);
        if (file.open(QIODevice::ReadOnly)) {
            const QString svg = QString::fromUtf8(file.readAll());
            if (wholeSvg(svg)) {
                remember(key, tex, {svg, {}});
                error->clear();
                return svg;
            }
        }
    }
    const Converted converted = MathJax::instance().convert(tex, font);
    ++conversions;
    // Mistakes stay in memory only: they are fixed as soon as they're made.
    if (converted.error.isEmpty() && !path.isEmpty() && QDir().mkpath(QFileInfo(path).path())) {
        QSaveFile file(path);
        if (file.open(QIODevice::WriteOnly)) {
            file.write(converted.svg.toUtf8());
            file.commit();
        }
    }
    remember(key, tex, converted);
    *error = converted.error;
    return converted.svg;
}
QString texError(const QString &tex, const QString &font) {
    {
        QMutexLocker lock(&cacheMutex);
        if (const auto known = memory.object(mistakeKey(tex)))
            return known->error;
    }
    QString error;
    texToSvg(tex, &error, font);
    return error;
}
void prepareTex() { MathJax::instance().prepare(); }
void setTexCacheDirectory(const QString &chosen) {
    QMutexLocker lock(&cacheMutex);
    directory = chosen;
    directoryChosen = true;
}
void clearTexMemoryCache() {
    QMutexLocker lock(&cacheMutex);
    memory.clear();
}
int texConversions() { return conversions.load(); }

#include "tex.moc"
