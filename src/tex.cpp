#include "tex.h"
#include <QCache>
#include <QFile>
#include <QJSEngine>
#include <QLoggingCategory>
#include <QMutex>
#include <memory>

namespace {
struct Converted {
    QString svg, error;
};
// A QJSEngine belongs to the thread that made it, and slides render on several threads, so
// each thread loads MathJax once, on its first formula.
struct MathJax {
    QJSEngine engine;
    QJSValue convert;
    QString loadError;
    MathJax() {
        QFile file(":/vendor/mathjax.js");
        if (!file.open(QIODevice::ReadOnly)) {
            loadError = "MathJax is missing from this build";
            return;
        }
        // The minified bundle refers to functions before their declarations, which is valid
        // JavaScript but makes Qt log hundreds of lint warnings on every thread that loads it.
        // Hype sets no other rules, and its QML doesn't need this lint at run time.
        QLoggingCategory::setFilterRules("qt.qml.usedbeforedeclared=false");
        const QJSValue loaded = engine.evaluate(QString::fromUtf8(file.readAll()), "mathjax.js");
        convert = engine.globalObject().property("hypeMath").property("hypeTexToSvg");
        if (loaded.isError() || !convert.isCallable())
            loadError = "MathJax didn't load: " + loaded.toString();
    }
};
}
QString texToSvg(const QString &tex, QString *error) {
    static QMutex mutex;
    static QCache<QString, Converted> cache(4 * 1024 * 1024);
    {
        QMutexLocker lock(&mutex);
        if (const auto hit = cache.object(tex)) {
            *error = hit->error;
            return hit->svg;
        }
    }
    thread_local std::unique_ptr<MathJax> mathJax;
    if (!mathJax)
        mathJax = std::make_unique<MathJax>();
    Converted result;
    if (!mathJax->loadError.isEmpty()) {
        result.error = mathJax->loadError;
    } else {
        const QJSValue value = mathJax->convert.call({tex});
        if (value.isError())
            result.error = value.toString();
        else if (value.property("error").isString())
            result.error = value.property("error").toString();
        else
            result.svg = value.property("svg").toString();
    }
    *error = result.error;
    QMutexLocker lock(&mutex);
    cache.insert(tex, new Converted(result), qMax(1, int((tex.size() + result.svg.size()) * 2)));
    return result.svg;
}
