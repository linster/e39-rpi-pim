// MIME → what MailService returns, without Akonadi: testdata/mail/eml/.

#include "mailtext.h"

#include <QFile>
#include <QTest>

using namespace e39pim;

namespace {

std::shared_ptr<KMime::Message> load(const char *name)
{
    QFile file(QStringLiteral(E39PIM_TESTDATA "/mail/eml/") + QLatin1StringView(name));
    if (!file.open(QIODevice::ReadOnly)) {
        qWarning() << "Can't read" << file.fileName();
        return nullptr;
    }
    auto message = std::make_shared<KMime::Message>();
    message->setContent(KMime::CRLFtoLF(file.readAll()));
    message->parse();
    return message;
}

} // namespace

class MailTextTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void plain()
    {
        const auto m = load("plain.eml");
        QVERIFY(m);
        const auto text = mailtext::bodyText(*m);
        QVERIFY(!text.wasHtml);
        QVERIFY(text.text.startsWith(QLatin1StringView("Hi Stefan,\n\nyour E39 is due")));
        QVERIFY(text.text.endsWith(QLatin1StringView("Garage")));
        const auto from = mailtext::firstAddress(std::as_const(*m).from());
        QCOMPARE(from.name(), "Garage Service");
        QCOMPARE(from.email(), "service@garage.example");
        v1::MailMessage out;
        mailtext::addAttachments(*m, &out);
        QCOMPARE(out.attachments_size(), 0);
    }

    void htmlOnly()
    {
        const auto m = load("html-only.eml");
        const auto text = mailtext::bodyText(*m);
        QVERIFY(text.wasHtml);
        QVERIFY2(text.text.contains(QLatin1StringView("Club news")), qPrintable(text.text));
        QVERIFY2(text.text.contains(QLatin1StringView("Spring meet in Regina.")), qPrintable(text.text));
        QVERIFY2(text.text.contains(QLatin1StringView("Ride safe!")), qPrintable(text.text));
        // No markup, no CSS.
        QVERIFY2(!text.text.contains(u'<') && !text.text.contains(QLatin1StringView("color")), qPrintable(text.text));
        QVERIFY2(!text.text.contains(QLatin1StringView("\n\n\n")), qPrintable(text.text));
        QCOMPARE(mailtext::firstAddress(std::as_const(*m).from()).name(), "E39 Club");
    }

    void alternativePrefersPlain()
    {
        const auto m = load("alternative.eml");
        const auto text = mailtext::bodyText(*m);
        QVERIFY(!text.wasHtml);
        QCOMPARE(text.text, QStringLiteral("Leaving Saturday at 8. Bring the cooler."));
        google::protobuf::RepeatedPtrField<v1::MailAddress> to;
        mailtext::addAddresses(std::as_const(*m).to(), &to);
        QCOMPARE(to.size(), 2);
        QCOMPARE(to.Get(1).name(), "Bob");
        QCOMPARE(to.Get(1).email(), "bob@example.com");
        QCOMPARE(mailtext::firstAddress(std::as_const(*m).replyTo()).email(), "trips@example.com");
    }

    void html()
    {
        // Alternative: the HTML part, although there's a plain one.
        QCOMPARE(mailtext::htmlBody(*load("alternative.eml")), QStringLiteral("<p>Leaving <b>Saturday</b> at 8. Bring the cooler.</p>"));
        // HTML-only: as is (decoded, with its <style>).
        const QString newsletter = mailtext::htmlBody(*load("html-only.eml"));
        QVERIFY(newsletter.startsWith(QLatin1StringView("<html><head><style>")));
        QVERIFY(newsletter.contains(QLatin1StringView("Spring&nbsp;meet in <b>Regina</b>")));
        // None.
        QVERIFY(mailtext::htmlBody(*load("plain.eml")).isEmpty());
        QVERIFY(mailtext::htmlBody(*load("attachment.eml")).isEmpty());
    }

    void attachment()
    {
        const auto m = load("attachment.eml");
        QCOMPARE(mailtext::bodyText(*m).text, QStringLiteral("Your new policy is attached."));
        v1::MailMessage out;
        mailtext::addAttachments(*m, &out);
        QCOMPARE(out.attachments_size(), 1);
        QCOMPARE(out.attachments(0).filename(), "policy.pdf");
        QCOMPARE(out.attachments(0).mime_type(), "application/pdf");
        QCOMPARE(out.attachments(0).size_bytes(), 82); // decoded, not base64
    }

    void latin1()
    {
        const auto m = load("latin1.eml");
        QCOMPARE(std::as_const(*m).subject()->asUnicodeString(), QStringLiteral("Café samedi"));
        QCOMPARE(mailtext::firstAddress(std::as_const(*m).from()).name(), "René");
        QCOMPARE(mailtext::bodyText(*m).text, QStringLiteral("On se voit au café samedi à 10h ?"));
    }

    void forwardedMessage()
    {
        const auto m = load("forwarded.eml");
        QCOMPARE(mailtext::bodyText(*m).text, QStringLiteral("See below."));
        v1::MailMessage out;
        mailtext::addAttachments(*m, &out);
        QCOMPARE(out.attachments_size(), 1);
        QCOMPARE(out.attachments(0).mime_type(), "message/rfc822");
        QCOMPARE(out.attachments(0).filename(), "Parts order.eml");
    }

    void mixedHtmlBodyWithPlainFooter()
    {
        auto m = std::make_shared<KMime::Message>();
        m->setContent(QByteArrayLiteral(
            "From: List <list@example.com>\n"
            "Subject: HTML with footer\n"
            "MIME-Version: 1.0\n"
            "Content-Type: multipart/mixed; boundary=\"mix\"\n"
            "\n"
            "--mix\n"
            "Content-Type: text/html; charset=utf-8\n"
            "\n"
            "<p>Important <b>meeting</b> tomorrow.</p>\n"
            "--mix\n"
            "Content-Type: text/plain; charset=utf-8\n"
            "\n"
            "-- \n"
            "To unsubscribe click here.\n"
            "--mix--\n"));
        m->parse();
        const auto text = mailtext::bodyText(*m);
        QVERIFY(text.wasHtml);
        QVERIFY2(text.text.contains(QLatin1StringView("Important meeting tomorrow.")), qPrintable(text.text));
        QVERIFY2(!text.text.contains(QLatin1StringView("unsubscribe")), qPrintable(text.text));
    }

    void addresses()
    {
        KMime::Types::Mailbox mailbox;
        v1::MailAddress in;
        in.set_name(" Anna ");
        in.set_email("anna@example.com");
        QVERIFY(mailtext::parseAddress(in, &mailbox));
        QCOMPARE(mailbox.name(), QStringLiteral("Anna"));
        QCOMPARE(mailbox.address(), QByteArray("anna@example.com"));
        for (const char *bad : {"", "anna", "anna@", "@example.com", "a b@example.com", "anna@example"}) {
            in.set_email(bad);
            QVERIFY2(!mailtext::parseAddress(in, &mailbox), bad);
        }
    }

    void extractAndBuildAttachments()
    {
        // Existing testdata attachment.eml: decoded PDF bytes match metadata size.
        const auto m = load("attachment.eml");
        v1::AttachmentData extracted;
        QVERIFY(mailtext::extractAttachment(*m, 0, &extracted));
        QCOMPARE(extracted.filename(), "policy.pdf");
        QCOMPARE(extracted.mime_type(), "application/pdf");
        QCOMPARE(static_cast<int>(extracted.data().size()), 82);
        QVERIFY(QByteArray::fromStdString(extracted.data()).startsWith("%PDF-"));
        QVERIFY(!mailtext::extractAttachment(*m, -1, &extracted));
        QVERIFY(!mailtext::extractAttachment(*m, 1, &extracted));

        // Forwarded message/rfc822 attachment.
        const auto fwd = load("forwarded.eml");
        v1::AttachmentData fwdAtt;
        QVERIFY(mailtext::extractAttachment(*fwd, 0, &fwdAtt));
        QCOMPARE(fwdAtt.filename(), "Parts order.eml");
        QCOMPARE(fwdAtt.mime_type(), "message/rfc822");
        QVERIFY(QByteArray::fromStdString(fwdAtt.data()).contains("Subject: Parts order"));

        // MIME type validation.
        QVERIFY(mailtext::isValidMimeType(""));
        QVERIFY(mailtext::isValidMimeType("image/jpeg"));
        QVERIFY(mailtext::isValidMimeType("application/vnd.openxmlformats-officedocument.wordprocessingml.document"));
        QVERIFY(!mailtext::isValidMimeType("notamimetype"));
        QVERIFY(!mailtext::isValidMimeType("text/plain; charset=utf-8"));
        QVERIFY(!mailtext::isValidMimeType("text/plain\r\nBcc: evil@example.com"));

        // Round-trip arbitrary binary payload (including NULs and high bytes) through base64 MIME.
        QByteArray binary;
        for (int i = 0; i < 256; ++i) {
            binary.append(static_cast<char>(i));
        }
        v1::AttachmentData outgoing;
        outgoing.set_filename("photo.jpg");
        outgoing.set_mime_type("image/jpeg");
        outgoing.set_data(binary.constData(), static_cast<size_t>(binary.size()));

        auto built = std::make_shared<KMime::Message>();
        built->from()->addAddress("stefan@example.com");
        built->to()->addAddress("anna@example.com");
        built->subject()->fromUnicodeString(QStringLiteral("Binary test"));
        built->contentType()->setMimeType("multipart/mixed");
        built->contentType()->setBoundary(KMime::multiPartBoundary());
        auto body = std::make_unique<KMime::Content>();
        body->contentType()->setMimeType("text/plain");
        body->contentType()->setCharset("utf-8");
        body->setBody("See attached.");
        built->appendContent(std::move(body));
        built->appendContent(mailtext::buildAttachmentPart(outgoing));
        built->assemble();

        const QByteArray wire = built->encodedContent();
        QVERIFY(wire.contains("Content-Transfer-Encoding: base64"));
        auto reparsed = std::make_shared<KMime::Message>();
        reparsed->setContent(KMime::CRLFtoLF(wire));
        reparsed->parse();

        v1::MailMessage msgOut;
        mailtext::addAttachments(*reparsed, &msgOut);
        QCOMPARE(msgOut.attachments_size(), 1);
        QCOMPARE(msgOut.attachments(0).filename(), "photo.jpg");
        QCOMPARE(msgOut.attachments(0).mime_type(), "image/jpeg");
        QCOMPARE(msgOut.attachments(0).size_bytes(), 256);

        v1::AttachmentData roundTripped;
        QVERIFY(mailtext::extractAttachment(*reparsed, 0, &roundTripped));
        QCOMPARE(roundTripped.filename(), "photo.jpg");
        QCOMPARE(roundTripped.mime_type(), "image/jpeg");
        QCOMPARE(QByteArray::fromStdString(roundTripped.data()), binary);
    }
};

QTEST_MAIN(MailTextTest)

#include "mailtext_test.moc"
