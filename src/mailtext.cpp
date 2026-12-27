#include "mailtext.h"

#include <KMime/Util>

#include <QRegularExpression>
#include <QTextDocument>

namespace e39pim::mailtext {

namespace {

// Text and HTML candidates for the body, found walking the MIME tree
// without descending into attachments.
struct Candidates {
    const KMime::Content *plain = nullptr;
    const KMime::Content *html = nullptr;
};

void findBody(const KMime::Content *content, Candidates *found)
{
    if (found->plain) {
        return;
    }
    const auto *type = content->contentType();
    if (type && type->isMultipart()) {
        const bool alternative = type->isSubtype("alternative");
        for (const auto *child : content->contents()) {
            findBody(child, found);
            // multipart/alternative: keep looking so text/plain wins over
            // text/html in any order. Other multiparts (multipart/mixed,
            // multipart/related): stop once a body part is found so a later
            // inline text/plain footer doesn't replace an HTML-only body.
            if (found->plain || (!alternative && found->html)) {
                return;
            }
        }
        return;
    }
    // The top-level part is the body even if it's marked as an attachment
    // (some mailers do that); deeper ones are attachments then.
    if (content->parent() && KMime::isAttachment(content)) {
        return;
    }
    if (!type || type->isPlainText()) {
        found->plain = content;
    } else if (type->isHTMLText() && !found->html) {
        found->html = content;
    }
}

QString attachmentName(const KMime::Content *content)
{
    if (const auto *disposition = content->contentDisposition(); disposition && !disposition->filename().isEmpty()) {
        return disposition->filename();
    }
    if (const auto *type = content->contentType(); type && !type->name().isEmpty()) {
        return type->name();
    }
    if (content->bodyIsMessage()) {
        if (const auto message = content->bodyAsMessage(); message && message->subject() && !message->subject()->asUnicodeString().isEmpty()) {
            return message->subject()->asUnicodeString() + QStringLiteral(".eml");
        }
        return QStringLiteral("message.eml");
    }
    return QStringLiteral("attachment");
}

// The first HTML body part, not descending into attachments.
const KMime::Content *findHtml(const KMime::Content *content)
{
    const auto *type = content->contentType();
    if (type && type->isMultipart()) {
        for (const auto *child : content->contents()) {
            if (const auto *html = findHtml(child)) {
                return html;
            }
        }
        return nullptr;
    }
    if (content->parent() && KMime::isAttachment(content)) {
        return nullptr;
    }
    return type && type->isHTMLText() ? content : nullptr;
}

} // namespace

QString htmlBody(const KMime::Message &message)
{
    const auto *html = findHtml(&message);
    return html ? html->decodedText() : QString();
}

QString htmlToText(const QString &html)
{
    QString source = html;
    // QTextDocument shows the contents of <style>/<script> blocks in some
    // mails (e.g. outside <head>); drop them first.
    static const QRegularExpression styleOrScript(QStringLiteral("<(style|script)\\b[^>]*>.*?</\\1\\s*>"),
                                                  QRegularExpression::CaseInsensitiveOption | QRegularExpression::DotMatchesEverythingOption);
    source.remove(styleOrScript);
    QTextDocument document;
    document.setHtml(source);
    QString text = document.toPlainText();
    text.replace(QChar::Nbsp, u' ');
    text.replace(QChar::LineSeparator, u'\n');
    text.replace(QChar::ParagraphSeparator, u'\n');
    // Layout tables and empty paragraphs leave runs of blank lines.
    static const QRegularExpression trailingSpaces(QStringLiteral("[ \\t]+\\n"));
    static const QRegularExpression blankLines(QStringLiteral("\\n{3,}"));
    text.replace(trailingSpaces, QStringLiteral("\n"));
    text.replace(blankLines, QStringLiteral("\n\n"));
    return text.trimmed();
}

Text bodyText(const KMime::Message &message)
{
    Candidates found;
    findBody(&message, &found);
    if (found.plain) {
        return {found.plain->decodedText(KMime::Content::TrimNewlines), false};
    }
    if (found.html) {
        return {htmlToText(found.html->decodedText()), true};
    }
    return {};
}

void addAttachments(KMime::Message &message, v1::MailMessage *out)
{
    int index = 0;
    for (const auto *content : message.attachments()) {
        auto *attachment = out->add_attachments();
        attachment->set_index(index++);
        attachment->set_filename(attachmentName(content).toStdString());
        const auto *type = content->contentType();
        attachment->set_mime_type(type ? QString::fromLatin1(type->mimeType()).toStdString() : "application/octet-stream");
        attachment->set_size_bytes(content->bodyIsMessage() ? content->encodedBody().size() : content->decodedBody().size());
    }
}

bool extractAttachment(KMime::Message &message, int index, v1::AttachmentData *out)
{
    const auto parts = message.attachments();
    if (index < 0 || index >= parts.size()) {
        return false;
    }
    const auto *content = parts.at(index);
    out->set_filename(attachmentName(content).toStdString());
    const auto *type = content->contentType();
    out->set_mime_type(type ? QString::fromLatin1(type->mimeType()).toStdString() : "application/octet-stream");
    const QByteArray bytes = content->bodyIsMessage() ? content->encodedBody() : content->decodedBody();
    out->set_data(bytes.constData(), static_cast<size_t>(bytes.size()));
    return true;
}

bool isValidMimeType(const std::string &mimeType)
{
    const QString trimmed = QString::fromStdString(mimeType).trimmed();
    if (trimmed.isEmpty()) {
        return true;
    }
    static const QRegularExpression valid(QStringLiteral("^[A-Za-z0-9!#$&^_.+-]+/[A-Za-z0-9!#$&^_.+-]+$"));
    return valid.match(trimmed).hasMatch();
}

std::unique_ptr<KMime::Content> buildAttachmentPart(const v1::AttachmentData &in)
{
    auto part = std::make_unique<KMime::Content>();
    const QString mimeTypeStr = QString::fromStdString(in.mime_type()).trimmed();
    const QByteArray mimeType = mimeTypeStr.isEmpty() ? QByteArrayLiteral("application/octet-stream") : mimeTypeStr.toLatin1();
    QString filename = QString::fromStdString(in.filename()).trimmed();
    filename.remove(u'\r');
    filename.remove(u'\n');
    if (filename.isEmpty()) {
        filename = QStringLiteral("attachment");
    }
    part->contentType()->setMimeType(mimeType);
    part->contentType()->setName(filename);
    part->contentDisposition()->setDisposition(KMime::Headers::CDattachment);
    part->contentDisposition()->setFilename(filename);
    part->contentTransferEncoding()->setEncoding(KMime::Headers::CEbase64);
    part->setBody(QByteArray(in.data().data(), static_cast<qsizetype>(in.data().size())));
    return part;
}

bool parseAddress(const v1::MailAddress &in, KMime::Types::Mailbox *out)
{
    const QString email = QString::fromStdString(in.email()).trimmed();
    static const QRegularExpression valid(QStringLiteral("^[^@\\s<>,;\"]+@[^@\\s<>,;\"]+\\.[^@\\s<>,;\"]+$"));
    if (!valid.match(email).hasMatch()) {
        return false;
    }
    out->setAddress(email.toUtf8());
    out->setName(QString::fromStdString(in.name()).trimmed());
    return true;
}

} // namespace e39pim::mailtext
