// Mail settings discovery without the network: autoconfig files (the ISPDB
// format) and the address helpers.

#include "maildiscovery.h"

#include <QTest>

using namespace e39pim;

namespace {

QByteArray config(const QString &imapAuth, const QString &smtpAuth, const QString &extra = {})
{
    return QStringLiteral(R"(<?xml version="1.0"?>
<clientConfig version="1.1">
  <emailProvider id="example.com">
    <domain>example.com</domain>
    <displayName>Example Mail</displayName>
    <displayShortName>Example</displayShortName>
    %3
    <incomingServer type="imap">
      <hostname>imap.%EMAILDOMAIN%</hostname>
      <port>993</port>
      <socketType>SSL</socketType>
      <username>%EMAILLOCALPART%</username>
      %1
    </incomingServer>
    <outgoingServer type="smtp">
      <hostname>smtp.example.com</hostname>
      <port>587</port>
      <socketType>STARTTLS</socketType>
      <username>%EMAILADDRESS%</username>
      %2
    </outgoingServer>
  </emailProvider>
</clientConfig>)")
        .arg(imapAuth, smtpAuth, extra)
        .toUtf8();
}

} // namespace

class MailDiscoveryTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void addresses()
    {
        QCOMPARE(maildiscovery::domainOf(QStringLiteral("a@Example.COM")), QStringLiteral("example.com"));
        QCOMPARE(maildiscovery::domainOf(QStringLiteral(" a.b@mail.example.org ")), QStringLiteral("mail.example.org"));
        QVERIFY(maildiscovery::domainOf(QStringLiteral("example.com")).isEmpty());
        QVERIFY(maildiscovery::domainOf(QStringLiteral("@example.com")).isEmpty());
        QVERIFY(maildiscovery::domainOf(QStringLiteral("a@")).isEmpty());
        QVERIFY(maildiscovery::domainOf(QStringLiteral("a b@example.com")).isEmpty());
        QVERIFY(maildiscovery::domainOf(QStringLiteral("a@nodot")).isEmpty());
        QVERIFY(maildiscovery::domainOf(QStringLiteral("a@example.com/../../etc/passwd")).isEmpty());
        QVERIFY(maildiscovery::domainOf(QStringLiteral("a@example.com?x=1")).isEmpty());
        QVERIFY(maildiscovery::domainOf(QStringLiteral("a@example.com#frag")).isEmpty());
        QVERIFY(maildiscovery::domainOf(QStringLiteral("a@.example.com")).isEmpty());
        QVERIFY(maildiscovery::domainOf(QStringLiteral("a@example..com")).isEmpty());

        QCOMPARE(maildiscovery::baseDomain(QStringLiteral("aspmx.l.google.com")), QStringLiteral("google.com"));
        QCOMPARE(maildiscovery::baseDomain(QStringLiteral("in1-smtp.messagingengine.com")), QStringLiteral("messagingengine.com"));
        QCOMPARE(maildiscovery::baseDomain(QStringLiteral("example.com")), QStringLiteral("example.com"));
    }

    void password()
    {
        const auto found = maildiscovery::parseAutoconfig(config(QStringLiteral("<authentication>password-cleartext</authentication>"),
                                                                 QStringLiteral("<authentication>password-encrypted</authentication>")),
                                                          QStringLiteral("stefan@example.com"));
        QVERIFY(found);
        QCOMPARE(found->providerName, QStringLiteral("Example Mail"));
        QVERIFY(!found->appPasswordNeeded);
        const auto &imap = found->settings.imap();
        QCOMPARE(imap.host(), "imap.example.com");
        QCOMPARE(imap.port(), 993);
        QCOMPARE(imap.security(), v1::MAIL_SECURITY_TLS);
        QCOMPARE(imap.username(), "stefan");
        QCOMPARE(imap.auth(), v1::MAIL_AUTH_METHOD_PASSWORD);
        const auto &smtp = found->settings.smtp();
        QCOMPARE(smtp.security(), v1::MAIL_SECURITY_STARTTLS);
        QCOMPARE(smtp.username(), "stefan@example.com");
        QCOMPARE(smtp.auth(), v1::MAIL_AUTH_METHOD_PASSWORD_ENCRYPTED);
    }

    void oauthFirst()
    {
        // Gmail's entry: OAuth2 first, a password (app password) works too.
        const QString both = QStringLiteral("<authentication>OAuth2</authentication><authentication>password-cleartext</authentication>");
        const auto found = maildiscovery::parseAutoconfig(config(both, both), QStringLiteral("stefan@example.com"));
        QVERIFY(found);
        QVERIFY(found->appPasswordNeeded);
        QCOMPARE(found->settings.imap().auth(), v1::MAIL_AUTH_METHOD_PASSWORD);
    }

    void oauthOnly()
    {
        const QString oauth = QStringLiteral("<authentication>OAuth2</authentication>");
        const auto found = maildiscovery::parseAutoconfig(config(oauth, oauth), QStringLiteral("stefan@example.com"));
        QVERIFY(found);
        QCOMPARE(found->settings.imap().auth(), v1::MAIL_AUTH_METHOD_OAUTH2);
        QCOMPARE(found->settings.smtp().auth(), v1::MAIL_AUTH_METHOD_OAUTH2);
        QVERIFY(found->appPasswordNeeded);
    }

    void preferPasswordServer()
    {
        // A second IMAP server (listed first) that only takes OAuth2: the
        // password one is used.
        const QString extra = QStringLiteral(R"(<incomingServer type="imap"><hostname>oauth.example.com</hostname><port>993</port>
            <socketType>SSL</socketType><username>%EMAILADDRESS%</username><authentication>OAuth2</authentication></incomingServer>)");
        const QString pw = QStringLiteral("<authentication>password-cleartext</authentication>");
        const auto found = maildiscovery::parseAutoconfig(config(pw, pw, extra), QStringLiteral("stefan@example.com"));
        QVERIFY(found);
        QCOMPARE(found->settings.imap().host(), "imap.example.com");
    }

    void incomplete()
    {
        // No IMAP (POP3 only), broken XML: nothing.
        const QByteArray pop = config(QString(), QString()).replace("type=\"imap\"", "type=\"pop3\"");
        QVERIFY(!maildiscovery::parseAutoconfig(pop, QStringLiteral("stefan@example.com")));
        QVERIFY(!maildiscovery::parseAutoconfig("<clientConfig><emailProvider>", QStringLiteral("stefan@example.com")));
        QVERIFY(!maildiscovery::parseAutoconfig("<html>Not found</html>", QStringLiteral("stefan@example.com")));
    }
};

QTEST_GUILESS_MAIN(MailDiscoveryTest)
#include "maildiscovery_test.moc"
