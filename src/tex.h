#pragma once
#include <QString>
// One display formula in TeX, drawn by the bundled MathJax as a single <svg>, with \text in
// font. On a mistake it returns nothing and names the mistake in error. Formulas drawn
// before, in this run or an earlier one, come from a cache without loading MathJax.
QString texToSvg(const QString &tex, QString *error, const QString &font = "JetBrains Mono");
// The mistake in a formula, or nothing. A mistake doesn't depend on the font, so a formula
// drawn before in any font needs no MathJax; a new one is drawn in font, ready for its slide.
QString texError(const QString &tex, const QString &font = "JetBrains Mono");
// Starts loading MathJax in the background, so the first new formula doesn't wait for it.
void prepareTex();
// Where drawn formulas are kept between runs; empty keeps them in memory only.
void setTexCacheDirectory(const QString &directory);
// For tests: forget the formulas kept in memory, and count the ones MathJax drew.
void clearTexMemoryCache();
int texConversions();
