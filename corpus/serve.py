#!/usr/bin/env python3
"""Corpus server for Phase 0.

Serves corpus/local/ plus two endpoints the settle policy cannot be tested
without:

    /slow?ms=N   responds after N milliseconds
    /hang        accepts the request and never responds

Threaded on purpose: /hang must not block anything else.

HTML is served without a charset parameter, so a document's own (possibly
lying) declaration stays authoritative -- see local/08-messy.html.
"""

import argparse
import base64
import email
import email.policy
import hashlib
from html import escape
import json
import os
import re
import sys
import threading
import time
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs, parse_qsl

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "local")

# A hang is only "forever" from the page's point of view. Cap it so the
# server can still be shut down cleanly.
HANG_CAP_SECONDS = 120

# Fixed credentials for the login gate. These are corpus fixtures served from
# localhost and guard nothing; they are not secrets.
LOGIN_USER = "corpus"
LOGIN_PASSWORD = "fixture-password"
LOGIN_TOKEN = "form-token-1"
FORM_COOKIE = "login_form"
SESSION_COOKIE = "corpus_session"
SESSION_VALUE = "session-ok"

# Fixed HTTP authentication fixtures, local and guarding nothing.
AUTH_USER = "distill"
AUTH_PASSWORD = "fixture-auth-password"
DIGEST_REALM = "Distill Digest"
DIGEST_NONCE = "distillnonce123"
DIGEST_OPAQUE = "distillopaque"


class CorpusHandler(SimpleHTTPRequestHandler):
    quiet = False

    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=ROOT, **kwargs)

    def do_GET(self):
        route = urlparse(self.path)

        if route.path == "/samesite-server":
            page = (
                "<!doctype html><meta charset=\"utf-8\"><title>Server SameSite</title>"
                "<p id=\"content\">SERVER-SAMESITE-PENDING</p><script>"
                "(async () => {"
                "const same = await (await fetch('/cookie-echo')).json();"
                "const cross = await (await fetch("
                "`http://localhost:${location.port}/cookie-echo`, {credentials: 'include'}"
                ")).json();"
                "const ok = same.cookie.includes('server_strict=1') && "
                "!cross.cookie.includes('server_strict=1');"
                "document.getElementById('content').textContent = "
                "ok ? 'SERVER-SAMESITE-OK' : 'SERVER-SAMESITE-FAIL';"
                "})();"
                "</script>"
            ).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Set-Cookie", "server_strict=1; Path=/; SameSite=Strict")
            self.send_header("Content-Length", str(len(page)))
            self.end_headers()
            self.wfile.write(page)
            return
        if route.path == "/import-large.css":
            self._css_response("/*" + ("x" * (600 * 1024)) +
                               "*/#import-large { height: 99px; }")
            return
        if route.path.startswith("/import-deep/"):
            try:
                depth = int(route.path.rsplit("/", 1)[1].removesuffix(".css"))
            except ValueError:
                self.send_error(404)
                return
            if depth > 8:
                self.send_error(404)
                return
            self._css_response(
                f'@import url("/import-deep/{depth + 1}.css");'
                f"#depth-{depth} {{ height: {10 + depth}px; }}"
            )
            return
        if route.path == "/auth-long-header":
            challenge = 'Basic realm="' + ("A" * 2000) + '"\tX'
            self._send_body(401, "text/html; charset=utf-8",
                            b"<!doctype html><title>Authentication</title><p>AUTH-REQUIRED-LONG</p>",
                            challenge)
            return
        if route.path.startswith("/iframe-deep/"):
            name = route.path.rsplit("/", 1)[-1]
            try:
                depth = int(name.removesuffix(".html"))
            except ValueError:
                self.send_error(404)
                return
            if depth < 0 or depth > 5:
                self.send_error(404)
                return
            child = (f'<iframe src="/iframe-deep/{depth + 1}.html"></iframe>'
                     if depth < 5 else "")
            page = (
                f"<!doctype html><meta charset=\"utf-8\"><title>Deep frame {depth}</title>"
                f"<body><p>IFRAME-DEEP-{depth}</p>{child}</body>"
            ).encode("utf-8")
            self._send_body(200, "text/html; charset=utf-8", page)
            return
        if route.path == "/iframe-large.html":
            padding = "x" * (600 * 1024)
            page = (
                "<!doctype html><meta charset=\"utf-8\"><title>Large frame</title>"
                "<body><p>IFRAME-LARGE-SECRET</p><!--" + padding + "--></body>"
            ).encode("utf-8")
            self._send_body(200, "text/html; charset=utf-8", page)
            return
        if route.path == "/auth-subresource":
            if not self._basic_authorized():
                self._auth_page(401, "AUTH-REQUIRED-BASIC", 'Basic realm="Distill Basic"')
                return
            page = (
                "<!doctype html><meta charset=\"utf-8\"><title>Auth subresource</title>"
                "<link rel=\"stylesheet\" href=\"/auth-style.css\">"
                "<main><p id=\"content\">AUTH-SUBRESOURCE-PENDING</p>"
                "<div id=\"auth-css\"></div></main>"
                "<script src=\"/auth-script.js\"></script>"
                "<script>"
                "(async () => {"
                "const fetchData = await (await fetch('/auth-data')).json();"
                "const xhrData = await new Promise((resolve, reject) => {"
                "const x = new XMLHttpRequest(); x.open('GET', '/auth-data');"
                "x.onload = () => { try { resolve(JSON.parse(x.responseText)); } catch (e) { reject(e); } };"
                "x.onerror = () => reject(new Error('xhr error')); x.send(); });"
                "const omitted = await fetch('/auth-data', {credentials: 'omit'});"
                "const cross = await fetch(`http://localhost:${location.port}/auth-data`, {credentials: 'include'});"
                "const css = document.getElementById('auth-css').getBoundingClientRect();"
                "const ok = window.authScriptLoaded === true && fetchData.ok === 'auth-data-ok' &&"
                "xhrData.ok === 'auth-data-ok' && omitted.status === 401 && cross.status === 401 &&"
                "css.width === 123 && css.height === 45;"
                "document.getElementById('content').textContent = ok ? 'AUTH-SUBRESOURCE-OK' : 'AUTH-SUBRESOURCE-FAIL';"
                "})();"
                "</script>"
            ).encode("utf-8")
            self._send_body(200, "text/html; charset=utf-8", page)
            return
        if route.path == "/auth-style.css":
            if not self._basic_authorized():
                self._send_body(401, "text/css", b"", 'Basic realm="Distill Basic"')
                return
            self._send_body(200, "text/css; charset=utf-8",
                            b"#auth-css { width: 123px; height: 45px; }")
            return
        if route.path == "/auth-script.js":
            if not self._basic_authorized():
                self._send_body(401, "text/javascript", b"", 'Basic realm="Distill Basic"')
                return
            self._send_body(200, "text/javascript; charset=utf-8",
                            b"window.authScriptLoaded = true;")
            return
        if route.path == "/auth-data":
            if not self._basic_authorized():
                self._send_body(401, "application/json", b"{\"error\":\"auth\"}",
                                'Basic realm="Distill Basic"')
                return
            self._json({"ok": "auth-data-ok"})
            return
        if route.path == "/auth-digest-subresource":
            if not self._digest_authorized(route.path):
                self._send_body(401, "text/html; charset=utf-8",
                                b"<!doctype html><title>Authentication</title><p>AUTH-REQUIRED-DIGEST</p>",
                                self._digest_challenge())
                return
            page = (
                "<!doctype html><meta charset=\"utf-8\"><title>Digest subresource</title>"
                "<main><p id=\"content\">AUTH-DIGEST-SUBRESOURCE-PENDING</p></main>"
                "<script>"
                "(async () => {"
                "const response = await fetch('/digest-auth');"
                "const text = await response.text();"
                "document.getElementById('content').textContent ="
                "response.status === 200 && text.includes('AUTH-OK-DIGEST')"
                "? 'AUTH-DIGEST-SUBRESOURCE-OK' : 'AUTH-DIGEST-SUBRESOURCE-FAIL';"
                "})();"
                "</script>"
            ).encode("utf-8")
            self._send_body(200, "text/html; charset=utf-8", page)
            return
        if route.path == "/auth-probe":
            page = (
                "<!doctype html><meta charset=\"utf-8\"><title>Auth probe</title>"
                "<main><p id=\"content\">AUTH-PROBE-PENDING</p></main>"
                "<script>"
                "(async () => {"
                "try {"
                "const response = await fetch('/auth-data');"
                "const data = await response.json();"
                "document.getElementById('content').textContent ="
                "data.ok === 'auth-data-ok' ? 'AUTH-PROBE-OK' : 'AUTH-PROBE-FAIL';"
                "} catch (error) {"
                "document.getElementById('content').textContent = 'AUTH-PROBE-FAIL';"
                "}"
                "})();"
                "</script>"
            ).encode("utf-8")
            self._send_body(200, "text/html; charset=utf-8", page)
            return
        if route.path == "/basic-auth":
            self._basic_auth()
            return

        if route.path == "/digest-auth":
            self._digest_auth(route.path)
            return

        if route.path == "/network-contract":
            self._request_contract("")
            return

        if route.path == "/cookie-echo":
            self._json({"cookie": self.headers.get("Cookie", "")})
            return

        if route.path == "/cookie-contract":
            page = (
                "<!doctype html><meta charset=\"utf-8\"><title>Cookie contract</title>"
                "<p id=\"content\">COOKIE-PENDING</p><script>"
                "(async () => {"
                "const before = document.cookie;"
                "const hidden = !before.includes('contract_httponly') && "
                "!before.includes('secret');"
                "const visible = before.includes('contract_visible=yes');"
                "document.cookie = 'script_attr=ok; Path=/; Max-Age=60';"
                "const attrOk = document.cookie.includes('script_attr=ok');"
                "document.cookie = 'script_bad=no; Path=/; HttpOnly';"
                "const refused = !document.cookie.includes('script_bad');"
                "const response = await fetch('/cookie-echo');"
                "const body = await response.json();"
                "const sent = body.cookie.includes('contract_httponly=secret') && "
                "body.cookie.includes('script_attr=ok');"
                "document.querySelector('#content').textContent = "
                "hidden && visible && attrOk && refused && sent"
                "? 'COOKIE-CONTRACT-OK' : 'COOKIE-CONTRACT-FAIL';"
                "})();"
                "</script>"
            ).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Set-Cookie", "contract_httponly=secret; Path=/; HttpOnly")
            self.send_header("Set-Cookie", "contract_visible=yes; Path=/")
            self.send_header("Content-Length", str(len(page)))
            self.end_headers()
            self.wfile.write(page)
            return

        if route.path == "/login":
            # The form carries a one-time token and sets the cookie that the
            # POST must send back with it.
            page = (
                "<!doctype html><meta charset=\"utf-8\"><title>Sign in</title>"
                "<form method=\"post\" action=\"/login\">"
                f"<input type=\"hidden\" name=\"token\" value=\"{LOGIN_TOKEN}\">"
                "<label for=\"user\">User</label><input id=\"user\" name=\"user\">"
                "<label for=\"password\">Password</label>"
                "<input id=\"password\" name=\"password\" type=\"password\">"
                "<button type=\"submit\">Sign in</button></form>"
                "<p id=\"content\">LOGIN-FORM</p>"
            ).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Set-Cookie", f"{FORM_COOKIE}={LOGIN_TOKEN}; Path=/")
            self.send_header("Content-Length", str(len(page)))
            self.end_headers()
            self.wfile.write(page)
            return

        if route.path == "/logout":
            self.send_error(405, "Sign out requires POST")
            return

        if route.path == "/account":
            cookies = self.headers.get("Cookie", "")
            signed_in = f"{SESSION_COOKIE}={SESSION_VALUE}" in cookies
            body = (
                "<!doctype html><meta charset=\"utf-8\"><title>"
                + ("Account" if signed_in else "Signed out")
                + "</title><main><h1>Account</h1>"
                + (f"<p id=\"content\">SIGNED-IN-AS-{LOGIN_USER}</p>"
                   "<p>The session cookie sent with this request was issued to a "
                   "different process. Reaching this page at all is the assertion: "
                   "it means the login outlived the run that performed it.</p>"
                   "<form method=\"post\" action=\"/logout\">"
                   "<button type=\"submit\">Sign out</button></form>"
                   if signed_in else
                   "<p id=\"content\">SIGNED-OUT</p>"
                   "<p>No valid session cookie accompanied this request.</p>")
                + "</main>"
            ).encode("utf-8")
            self.send_response(200 if signed_in else 401)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)
            return

        if route.path == "/network-redirect":
            self.send_response(302)
            self.send_header("Location", "/network-contract")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return

        if route.path == "/slow":
            qs = parse_qs(route.query)
            try:
                ms = max(0, min(30000, int(qs.get("ms", ["500"])[0])))
            except ValueError:
                ms = 500
            time.sleep(ms / 1000.0)
            self._json({"ok": "ok", "delayed_ms": ms})
            return

        if route.path == "/hang":
            # Never respond. The client's settle cap is what ends this.
            time.sleep(HANG_CAP_SECONDS)
            return

        if route.path == "/health":
            self._json({"ok": True, "root": ROOT})
            return

        if route.path == "/upload":
            try:
                length = max(0, int(self.headers.get("Content-Length", "0")))
            except ValueError:
                length = 0
            raw = self.rfile.read(length)
            content_type = self.headers.get("Content-Type", "")
            title = None
            filename = None
            file_bytes = b""
            ok = False
            if content_type.lower().startswith("multipart/form-data"):
                message = email.message_from_bytes(
                    b"Content-Type: " + content_type.encode("latin-1") +
                    b"\r\nMIME-Version: 1.0\r\n\r\n" + raw,
                    policy=email.policy.default)
                if message.is_multipart():
                    for part in message.iter_parts():
                        name = part.get_param("name", header="content-disposition")
                        payload = part.get_payload(decode=True) or b""
                        if name == "title":
                            title = payload.decode("utf-8", errors="replace")
                        elif name == "file":
                            filename = part.get_filename()
                            file_bytes = payload
                    ok = title is not None and filename is not None
            if ok:
                page = (
                    "<!doctype html><meta charset=\"utf-8\"><title>Uploaded</title>"
                    f"<p id=\"content\">UPLOAD-OK title={escape(title)} "
                    f"filename={escape(filename)} bytes={len(file_bytes)} "
                    f"hex={file_bytes.hex()}</p>"
                ).encode("utf-8")
                self.send_response(200)
            else:
                page = (
                    "<!doctype html><meta charset=\"utf-8\"><title>Upload rejected</title>"
                    "<p id=\"content\">UPLOAD-BAD</p>"
                ).encode("utf-8")
                self.send_response(400)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(page)))
            self.end_headers()
            self.wfile.write(page)
            return
        if route.path == "/forms-echo":
            self._form_echo("GET", route.query)
            return

        if route.path == "/redirect":
            target = parse_qs(route.query).get("to", ["/"])[0]
            if not target.startswith("/"):
                target = "/" + target
            self.send_response(302)
            self.send_header("Location", target)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return

        super().do_GET()

    def do_POST(self):
        route = urlparse(self.path)
        if route.path == "/login":
            try:
                length = max(0, int(self.headers.get("Content-Length", "0")))
            except ValueError:
                length = 0
            body = self.rfile.read(length).decode("utf-8", errors="replace")
            fields = parse_qs(body)
            user = (fields.get("user") or [""])[0]
            password = (fields.get("password") or [""])[0]
            token = (fields.get("token") or [""])[0]
            # The token ties the POST to the GET that issued the form, which is
            # the reason a login needs cookies to survive between two requests
            # at all: the pair only validates together.
            if user == LOGIN_USER and password == LOGIN_PASSWORD and token == LOGIN_TOKEN:
                self.send_response(303)
                self.send_header("Location", "/account")
                self.send_header("Set-Cookie",
                                 f"{SESSION_COOKIE}={SESSION_VALUE}; Path=/; HttpOnly")
                self.send_header("Content-Length", "0")
                self.end_headers()
            else:
                self.send_response(403)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                page = b"<!doctype html><title>Denied</title><p id=\"content\">LOGIN-REJECTED</p>"
                self.send_header("Content-Length", str(len(page)))
                self.end_headers()
                self.wfile.write(page)
            return
        if route.path == "/logout":
            # Expiring the same path-scoped cookie makes the following /account
            # request prove that logout survived a separate reader process.
            self.send_response(303)
            self.send_header("Location", "/login")
            self.send_header("Set-Cookie",
                             f"{SESSION_COOKIE}=; Path=/; Max-Age=0; HttpOnly")
            self.send_header("Content-Length", "0")
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            return
        if route.path == "/network-contract":
            try:
                length = max(0, int(self.headers.get("Content-Length", "0")))
            except ValueError:
                length = 0
            body = self.rfile.read(length).decode("utf-8", errors="replace")
            self._request_contract(body)
            return
        if route.path == "/body-echo":
            try:
                length = max(0, int(self.headers.get("Content-Length", "0")))
            except ValueError:
                length = 0
            raw = self.rfile.read(length)
            self._json({
                "method": self.command,
                "content_type": self.headers.get("Content-Type", ""),
                "body": raw.decode("utf-8", errors="replace"),
                "body_hex": raw.hex(),
            })
            return
        if route.path == "/upload":
            try:
                length = max(0, int(self.headers.get("Content-Length", "0")))
            except ValueError:
                length = 0
            raw = self.rfile.read(length)
            content_type = self.headers.get("Content-Type", "")
            title = None
            filename = None
            file_bytes = b""
            ok = False
            if content_type.lower().startswith("multipart/form-data"):
                message = email.message_from_bytes(
                    b"Content-Type: " + content_type.encode("latin-1") +
                    b"\r\nMIME-Version: 1.0\r\n\r\n" + raw,
                    policy=email.policy.default)
                if message.is_multipart():
                    for part in message.iter_parts():
                        name = part.get_param("name", header="content-disposition")
                        payload = part.get_payload(decode=True) or b""
                        if name == "title":
                            title = payload.decode("utf-8", errors="replace")
                        elif name == "file":
                            filename = part.get_filename()
                            file_bytes = payload
                    ok = title is not None and filename is not None
            if ok:
                page = (
                    "<!doctype html><meta charset=\"utf-8\"><title>Uploaded</title>"
                    f"<p id=\"content\">UPLOAD-OK title={escape(title)} "
                    f"filename={escape(filename)} bytes={len(file_bytes)} "
                    f"hex={file_bytes.hex()}</p>"
                ).encode("utf-8")
                self.send_response(200)
            else:
                page = (
                    "<!doctype html><meta charset=\"utf-8\"><title>Upload rejected</title>"
                    "<p id=\"content\">UPLOAD-BAD</p>"
                ).encode("utf-8")
                self.send_response(400)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(page)))
            self.end_headers()
            self.wfile.write(page)
            return
        if route.path == "/forms-echo":
            try:
                length = max(0, int(self.headers.get("Content-Length", "0")))
            except ValueError:
                length = 0
            body = self.rfile.read(length).decode("utf-8", errors="replace")
            self._form_echo("POST", body)
            return
        self.send_error(405)

    def _css_response(self, text):
        body = text.encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "text/css; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def _send_body(self, status, content_type, body, challenge=None):
        self.send_response(status)
        if challenge:
            self.send_header("WWW-Authenticate", challenge)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def _auth_page(self, status, body, challenge=None):
        title = "Authenticated" if status == 200 else "Authentication"
        page = (
            f"<!doctype html><meta charset=\"utf-8\"><title>{title}</title>"
            f"<main><p id=\"content\">{escape(body)}</p></main>"
        ).encode("utf-8")
        self._send_body(status, "text/html; charset=utf-8", page, challenge)

    def _basic_authorized(self):
        header = self.headers.get("Authorization", "")
        if not header.startswith("Basic "):
            return False
        try:
            decoded = base64.b64decode(header[6:]).decode("utf-8")
        except Exception:
            return False
        return decoded == f"{AUTH_USER}:{AUTH_PASSWORD}"

    def _basic_auth(self):
        challenge = 'Basic realm="Distill Basic"'
        if self._basic_authorized():
            self._auth_page(200, "AUTH-OK-BASIC")
            return
        self._auth_page(401, "AUTH-REQUIRED-BASIC", challenge)

    def _digest_challenge(self):
        return (
            f'Digest realm="{DIGEST_REALM}", nonce="{DIGEST_NONCE}", '
            f'qop="auth", algorithm=MD5, opaque="{DIGEST_OPAQUE}"'
        )

    def _digest_authorized(self, uri):
        header = self.headers.get("Authorization", "")
        if not header.startswith("Digest "):
            return False
        params = {}
        for match in re.finditer(r'(\w+)=("([^"]*)"|([^,\s]*))', header[7:]):
            params[match.group(1).lower()] = (
                match.group(3) if match.group(3) is not None else match.group(4)
            )
        if params.get("username") != AUTH_USER or params.get("uri") != uri:
            return False
        ha1 = hashlib.md5(
            f"{AUTH_USER}:{DIGEST_REALM}:{AUTH_PASSWORD}".encode()
        ).hexdigest()
        ha2 = hashlib.md5(f"GET:{uri}".encode()).hexdigest()
        qop = params.get("qop")
        if qop:
            expected = hashlib.md5(
                f"{ha1}:{params.get('nonce', '')}:{params.get('nc', '')}:"
                f"{params.get('cnonce', '')}:{qop}:{ha2}".encode()
            ).hexdigest()
        else:
            expected = hashlib.md5(
                f"{ha1}:{params.get('nonce', '')}:{ha2}".encode()
            ).hexdigest()
        return params.get("response", "").lower() == expected

    def _digest_auth(self, uri):
        if self._digest_authorized(uri):
            self._auth_page(200, "AUTH-OK-DIGEST")
            return
        self._auth_page(401, "AUTH-REQUIRED-DIGEST", self._digest_challenge())

    def _request_contract(self, body):
        payload = {
            "method": self.command,
            "body": body,
            "content_type": self.headers.get("Content-Type", ""),
            "x_contract": self.headers.get("X-Contract", ""),
            "accept": self.headers.get("Accept", ""),
            "language": self.headers.get("Accept-Language", ""),
            "referer": self.headers.get("Referer", ""),
            "cache_control": self.headers.get("Cache-Control", ""),
            "pragma": self.headers.get("Pragma", ""),
            "cookie": self.headers.get("Cookie", ""),
        }
        response = json.dumps(payload).encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("X-Contract-Response", "response-ok")
        self.send_header("Set-Cookie", "server_cookie=server; Path=/")
        self.send_header("Content-Length", str(len(response)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(response)

    def _form_echo(self, method, encoded):
        """Show successful form controls exactly as the server received them.

        This is a manual test endpoint, not an API: an HTML response makes the
        GTK reader's normal navigation path prove both GET and POST submission.
        """
        pairs = parse_qsl(encoded, keep_blank_values=True)
        rows = "".join(
            f"<tr><td>{escape(name)}</td><td>{escape(value)}</td></tr>"
            for name, value in pairs
        ) or "<tr><td colspan=\"2\">No successful controls were submitted.</td></tr>"
        page = f"""<!doctype html><meta charset=\"utf-8\">
<title>Form submission received</title><main>
<h1>Form submission received</h1>
<p id=\"content\">{escape(method)} request received by the local form lab.</p>
<table><caption>Successful controls</caption><thead><tr><th>Name</th><th>Value</th></tr></thead>
<tbody>{rows}</tbody></table>
<h2>Encoded request</h2><pre>{escape(encoded or "(empty)")}</pre>
<p><a href=\"/forms-lab.html\">Return to the form lab</a></p>
</main>"""
        body = page.encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def _json(self, payload):
        body = json.dumps(payload).encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def guess_type(self, path):
        ctype = super().guess_type(path)
        # Strip any charset so the document's own declaration governs.
        if ctype.startswith("text/html"):
            return "text/html"
        if path.endswith(".js"):
            return "text/javascript"
        # Media fixtures must arrive with an honest type: the reader decides
        # playable-or-download from the declared type, so a wrong one here
        # would make the audio gates pass for the wrong reason.
        media = {".mp3": "audio/mpeg", ".wav": "audio/wav", ".flac": "audio/flac",
                 ".opus": "audio/opus", ".ogg": "audio/ogg", ".m4a": "audio/mp4",
                 ".mp4": "video/mp4", ".webm": "video/webm"}
        for suffix, declared in media.items():
            if path.endswith(suffix):
                return declared
        return ctype

    def end_headers(self):
        self.send_header("Cache-Control", "no-store")
        super().end_headers()

    def log_message(self, fmt, *args):
        if not CorpusHandler.quiet:
            super().log_message(fmt, *args)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-p", "--port", type=int, default=8731)
    ap.add_argument("-q", "--quiet", action="store_true")
    args = ap.parse_args()

    CorpusHandler.quiet = args.quiet

    if not os.path.isdir(ROOT):
        sys.exit(f"corpus root not found: {ROOT}")

    httpd = ThreadingHTTPServer(("127.0.0.1", args.port), CorpusHandler)
    httpd.daemon_threads = True
    print(f"corpus on http://127.0.0.1:{args.port}/  (root: {ROOT})")
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        print("\nstopped")


if __name__ == "__main__":
    main()
