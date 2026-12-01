#include "syntax.h"
#include <KSyntaxHighlighting/AbstractHighlighter>
#include <KSyntaxHighlighting/Definition>
#include <KSyntaxHighlighting/Format>
#include <KSyntaxHighlighting/Repository>
#include <KSyntaxHighlighting/State>
#include <KSyntaxHighlighting/Theme>
#include <QColor>
#include <QHash>
#include <QTextBlock>
#include <QTextCursor>

namespace {
using namespace KSyntaxHighlighting;

Definition definitionFor(const QString &language) {
    // Definitions load their rules lazily. Keep each render thread's repository independent.
    static thread_local Repository repository;
    static const QHash<QString, QString> aliases{
        {"sh", "Bash"}, {"shell", "Bash"}, {"shellscript", "Bash"},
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
        m_state = {};
    }

    void applyTo(const QTextBlock &block) {
        if (definition().isValid()) {
            m_start = block.position();
            m_state = highlightLine(block.text(), m_state);
        }
    }

  protected:
    void applyFormat(int offset, int length, const Format &format) override {
        const QString role = colorRole(format, m_diff);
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
    QTextCursor m_cursor;
    const QVariantMap &m_palette;
    State m_state;
    int m_start = 0;
    bool m_diff = false;
};
}

void highlightCode(QTextDocument &document, const QVariantMap &palette) {
    SlideHighlighter highlighter(document, palette);
    QTextCursor changes(&document);
    changes.beginEditBlock();
    QString language, fence;
    for (QTextBlock block = document.begin(); block.isValid(); block = block.next()) {
        const auto format = block.blockFormat();
        const QString nextLanguage = format.stringProperty(QTextFormat::BlockCodeLanguage);
        const QString nextFence = format.stringProperty(QTextFormat::BlockCodeFence);
        if (nextLanguage != language || nextFence != fence) {
            language = nextLanguage;
            fence = nextFence;
            highlighter.startFence(language);
        }
        if (!language.isEmpty())
            highlighter.applyTo(block);
    }
    changes.endEditBlock();
}
