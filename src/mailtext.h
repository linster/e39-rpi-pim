// A MIME message (KMime) as the API gives it to clients: plain text,
// addresses, attachments. No Akonadi; unit-tested on testdata/mail/*.eml.
#pragma once

#include "e39pim_api/v1/mail.pb.h"

#include <KMime/Message>

#include <QString>

#include <memory>

namespace e39pim::mailtext {

struct Text {
    QString text;
    bool wasHtml = false;
};

// The body to show: the text/plain part (of multipart/alternative, or the
// first text part), else the HTML part turned into text. Charsets and
// transfer encodings decoded.
Text bodyText(const KMime::Message &message);

// The text/html body part, decoded (empty if there's none). Looks at the
// same parts as bodyText(), but takes the HTML alternative even when there
// is a plain one.
QString htmlBody(const KMime::Message &message);

// HTML → readable plain text (paragraphs and line breaks kept, no markup,
// no style/script contents).
QString htmlToText(const QString &html);

// Attachments: everything that isn't the body text (named parts, non-text
// parts, attached messages).
void addAttachments(KMime::Message &message, v1::MailMessage *out);

// Header (From, To, Cc, ...; null = absent) → API addresses.
template<typename Header>
void addAddresses(const Header *header, google::protobuf::RepeatedPtrField<v1::MailAddress> *out)
{
    if (!header) {
        return;
    }
    for (const auto &mailbox : header->mailboxes()) {
        auto *address = out->Add();
        address->set_name(mailbox.name().toStdString());
        address->set_email(QString::fromUtf8(mailbox.address()).toStdString());
    }
}

template<typename Header>
v1::MailAddress firstAddress(const Header *header)
{
    google::protobuf::RepeatedPtrField<v1::MailAddress> all;
    addAddresses(header, &all);
    return all.empty() ? v1::MailAddress() : all.Get(0);
}

// Parses "Name <a@b>, c@d" style user input; false if an address is
// malformed (no "@").
bool parseAddress(const v1::MailAddress &in, KMime::Types::Mailbox *out);

} // namespace e39pim::mailtext
