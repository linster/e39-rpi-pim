#!/usr/bin/env python3
"""An SMTP server that wants a login, for the mail account tests.

    smtp_auth_server.py PORT USER PASSWORD MAILDIR

Listens on 127.0.0.1:PORT, takes AUTH PLAIN/LOGIN without TLS for USER and
PASSWORD only, and stores what it gets in MAILDIR (with the envelope as
X-MailFrom/X-RcptTo headers, like `python -m aiosmtpd -c Mailbox`).
"""

import sys
import threading

from aiosmtpd.controller import Controller
from aiosmtpd.handlers import Mailbox
from aiosmtpd.smtp import AuthResult, LoginPassword


def main():
    port, user, password, maildir = sys.argv[1:5]

    def authenticate(server, session, envelope, mechanism, auth_data):
        ok = (isinstance(auth_data, LoginPassword)
              and auth_data.login.decode() == user
              and auth_data.password.decode() == password)
        # handled=False: aiosmtpd answers 535 itself (its default, True,
        # means the authenticator already answered: the client waits).
        return AuthResult(success=ok, handled=False)

    controller = Controller(
        Mailbox(maildir),
        hostname="127.0.0.1",
        port=int(port),
        authenticator=authenticate,
        auth_required=True,
        auth_require_tls=False,
    )
    controller.start()
    print(f"SMTP with login on 127.0.0.1:{port}", flush=True)
    threading.Event().wait()


if __name__ == "__main__":
    main()
