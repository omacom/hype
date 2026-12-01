#include "syntax.h"
#include <KSyntaxHighlighting/AbstractHighlighter>
#include <KSyntaxHighlighting/Definition>
#include <KSyntaxHighlighting/Format>
#include <KSyntaxHighlighting/Repository>
#include <KSyntaxHighlighting/State>
#include <KSyntaxHighlighting/Theme>
#include <QColor>
#include <QHash>
#include <QRegularExpression>
#include <QTextBlock>
#include <QTextCursor>

namespace {
using namespace KSyntaxHighlighting;

Definition definitionFor(const QString &language) {
    // Definitions load their rules lazily. Keep each render thread's repository independent.
    static thread_local Repository repository;
    static const QHash<QString, QString> aliases{
        {"sh", "Bash"}, {"shell", "Bash"}, {"shellscript", "Bash"},
        {"pkgbuild", "Bash"}, {"ksh", "Bash"}, {"pl", "Prolog"},
        {"react", "JSX"}, {"javascriptreact", "JSX"}, {"typescriptreact", "TSX"},
        {"patch", "Diff"}, {"md", "Markdown"}, {"yml", "YAML"},
        {"plain", "None"}, {"plaintext", "None"}, {"text", "None"}, {"txt", "None"}};
    const QString name = aliases.value(language.toLower(), language);
    auto definition = repository.definitionForName(name);
    if (!definition.isValid())
        definition = repository.definitionForFileName("snippet." + name.toLower());
    return definition;
}

QString colorRole(const Format &format, bool diff) {
    if (diff) {
        const QString name = format.name();
        if (name == "Added line" || name == "Changed line (new)")
            return "green";
        if (name == "Removed line" || name == "Changed line (old)")
            return "red";
        if (name == "Header" || name == "File")
            return "cyan";
    }
    if (format.textStyle() == Theme::Others && format.name() == "Attribute")
        return "yellow";
    static const QHash<Theme::TextStyle, QString> roles{
        {Theme::Keyword, "magenta"},    {Theme::ControlFlow, "magenta"},   {Theme::Import, "magenta"},
        {Theme::DataType, "yellow"},    {Theme::Attribute, "yellow"},      {Theme::BuiltIn, "yellow"},
        {Theme::Function, "accent"},   {Theme::Variable, "red"},          {Theme::Constant, "red"},
        {Theme::DecVal, "red"},         {Theme::BaseN, "red"},             {Theme::Float, "red"},
        {Theme::String, "green"},       {Theme::VerbatimString, "green"},  {Theme::SpecialString, "green"},
        {Theme::Char, "green"},         {Theme::SpecialChar, "cyan"},      {Theme::Operator, "cyan"},
        {Theme::Preprocessor, "cyan"},  {Theme::Comment, "dark_foreground"},
        {Theme::Documentation, "dark_foreground"}, {Theme::CommentVar, "dark_foreground"}};
    return roles.value(format.textStyle());
}

class SlideHighlighter : public AbstractHighlighter {
  public:
    SlideHighlighter(QTextDocument &document, const QVariantMap &palette)
        : m_cursor(&document), m_palette(palette) {}

    void startFence(const QString &language) {
        const Definition def = language.isEmpty() ? Definition{} : definitionFor(language);
        setDefinition(def);
        m_diff = def.name() == "Diff";
        m_oldRows = m_newRows = 0;
        m_state = {};
    }

    void applyTo(const QTextBlock &block) {
        if (!definition().isValid())
            return;
        const QString line = block.text();
        m_start = block.position();
        m_diffMarker = m_diff ? ambiguousDiffMarker(line) : QChar{};
        m_state = highlightLine(line, m_state);
    }

  protected:
    void applyFormat(int offset, int length, const Format &format) override {
        QString role = colorRole(format, m_diff);
        if (m_diffMarker == '-')
            role = "red";
        else if (m_diffMarker == '+')
            role = "green";
        if (role.isEmpty() || length <= 0)
            return;
        const QColor color(m_palette.value(role, m_palette.value("foreground")).toString());
        if (!color.isValid())
            return;
        QTextCharFormat properties;
        properties.setForeground(color);
        m_cursor.setPosition(m_start + offset);
        m_cursor.setPosition(m_start + offset + length, QTextCursor::KeepAnchor);
        m_cursor.mergeCharFormat(properties);
    }

  private:
    QChar ambiguousDiffMarker(const QString &line) {
        if (line.startsWith("@@")) {
            static const QRegularExpression range(R"(^@@ -\d+(?:,(\d+))? \+\d+(?:,(\d+))? @@)");
            const auto hunk = range.match(line);
            m_oldRows = m_newRows = 0;
            if (hunk.hasMatch()) {
                const auto oldCount = hunk.capturedView(1);
                const auto newCount = hunk.capturedView(2);
                m_oldRows = oldCount.isEmpty() ? 1 : oldCount.toInt();
                m_newRows = newCount.isEmpty() ? 1 : newCount.toInt();
            }
            return {};
        }
        if (line.isEmpty())
            return {};
        const QChar marker = line.front();
        const bool inHunk = m_oldRows > 0 || m_newRows > 0;
        if (marker == '-' || marker == ' ')
            m_oldRows = qMax(0, m_oldRows - 1);
        if (marker == '+' || marker == ' ')
            m_newRows = qMax(0, m_newRows - 1);
        // KDE gives file headers precedence even when these are lines inside a hunk.
        if ((line.startsWith("---") || line.startsWith("+++")) &&
            (inHunk || line.size() == 3 || !line[3].isSpace()))
            return marker;
        return {};
    }

    QTextCursor m_cursor;
    const QVariantMap &m_palette;
    State m_state;
    int m_start = 0;
    int m_oldRows = 0, m_newRows = 0;
    QChar m_diffMarker;
    bool m_diff = false;
};
}

void highlightCode(QTextDocument &document, const QVariantMap &palette) {
    SlideHighlighter highlighter(document, palette);
    QTextCursor changes(&document);
    changes.beginEditBlock();
    QString language, fence;
    int fenceId = 0;
    for (QTextBlock block = document.begin(); block.isValid(); block = block.next()) {
        const auto format = block.blockFormat();
        const QString nextLanguage = format.stringProperty(QTextFormat::BlockCodeLanguage);
        const QString nextFence = format.stringProperty(QTextFormat::BlockCodeFence);
        const int nextFenceId = format.intProperty(codeFenceIdProperty);
        if (nextLanguage != language || nextFence != fence || nextFenceId != fenceId) {
            language = nextLanguage;
            fence = nextFence;
            fenceId = nextFenceId;
            highlighter.startFence(language);
        }
        highlighter.applyTo(block);
    }
    changes.endEditBlock();
}
