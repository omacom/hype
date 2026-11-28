#pragma once
#include <QString>
// One display formula in TeX, drawn by the bundled MathJax as a single <svg>. On a mistake
// it returns nothing and names the mistake in error.
QString texToSvg(const QString &tex, QString *error);
