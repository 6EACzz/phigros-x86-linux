#!/usr/bin/env python3
"""TapTap SDK bridge helper: owns TLS and the OAuth device-code login.

phx-run cannot speak HTTPS: the build machine has libcurl.so.4 and libssl.so.3
but no development headers, so linking TLS into the C++ binary is not an
option.  This helper is spawned by host/src/tapsdk.cpp and owns that half.

Transport (host/src/tapsdk.cpp is the other end), one line each way:

    host -> helper   R <id> <json request>   one SDK request to handle
    host -> helper   P <json>                "anything ready?"
    helper -> host   K <id> <json>           reply for request <id>
    helper -> host   Z                       nothing pending (answer to P)
    helper -> host   S <json>                login status changed

S lines are unsolicited (the host does not answer them).  They carry the
device-code login state so the host can show the URL and the code in a window
overlay instead of only on stderr: a player who launched the game from a
desktop launcher has no terminal to read them from.

A request whose JSON has `"callback": false` has no proxy on the guest side, so
there is nothing to deliver; those are handled and never answered.  Every
reply is a single JSON string, because BridgeCallback has exactly one method,
`onResult(String)`.

Security: this process handles access tokens and profile data.  Nothing here
writes a payload to stdout or stderr -- only ids and method names.  Tokens are
held in memory and never cached to disk.
"""

import base64
import hashlib
import hmac
import json
import os
import random
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request

# --------------------------------------------------------------------------
# TapTap endpoints.  Both hosts appear in the game's own metadata; the CN one is
# what the client was configured with (see TDSCommonService.initWithConfig,
# which carries "isCN":true).
# --------------------------------------------------------------------------

AUTH_HOSTS = {
    True: "https://accounts.tapapis.cn",
    False: "https://accounts.tapapis.com",
}
API_HOSTS = {
    True: "https://open.tapapis.cn",
    False: "https://open.tapapis.com",
}
ANTI_HOST = "https://tds-tapsdk.cn.tapapis.com"

# From TDSCommonService.initWithConfig, read out of a real run.  These are the
# game's own public client credentials, not a user secret.
DEFAULT_CLIENT_ID = "rAK3FfdieFob2Nn8Am"
DEFAULT_CLIENT_TOKEN = "Qr9AEqtuoSVS3zeD6iVbM4ZC0AtkJcQ89tywVyi0"

# The device-code grant asks for exactly the scope the game requests in
# startTapLogin: {"permissions":["public_profile"]}.
DEFAULT_SCOPE = "public_profile"

HTTP_TIMEOUT = 20.0

# --------------------------------------------------------------------------
# State.  One lock, because the login flow runs on a worker thread while the
# protocol loop runs on the main thread.
# --------------------------------------------------------------------------

_lock = threading.Lock()
_client_id = DEFAULT_CLIENT_ID
_client_token = DEFAULT_CLIENT_TOKEN
_is_cn = True
_scope = DEFAULT_SCOPE

# Replies waiting to be picked up by the protocol loop.
_ready = []

# The login session, once a device-code flow has started.
_device_code = None
_user_code = None
_verification_uri = None
_verification_uri_complete = None
_poll_interval = None
_code_lifetime = None
_pending_polls = 0
_token = None
_token_expires = 0.0
_profile = None
_login_state = "none"      # none | pending | done | failed
_login_error = None
# (request_id, raw request) of each registerLoginCallback proxy to notify.  The
# whole request is kept because the reply envelope must echo its callbackId and
# onceTime.
_login_callbacks = []

# Anti-addiction state (used when CheckIfUserInCN triggers AntiAddiction.Auth).
_anti_callbacks = []
_anti_user_id = ""
_anti_use_age_range = True
_anti_token = ""
_anti_age = -1
_anti_remaining = 0
_anti_session_id = ""
_anti_gen = 0
_anti_running = False
_anti_hb_interval = 60


# Serialises whole protocol lines.  main() is the only writer today, but the
# login worker now broadcasts S lines too, and two unsynchronised write+flush
# pairs can interleave into a line that parses as neither.
_emit_lock = threading.Lock()


def log(msg):
    """Diagnostics go to stderr; the host reads stdout for the protocol."""
    sys.stderr.write("[tapsdk] %s\n" % msg)
    sys.stderr.flush()


# --------------------------------------------------------------------------
# HTTP.  urllib is enough: one POST, one GET, JSON in and out.
# --------------------------------------------------------------------------

def http_json(url, data=None, headers=None, timeout=HTTP_TIMEOUT, json_body=None):
    """Returns (status, parsed_json_or_text).  Never raises on HTTP errors."""
    body = None
    content_type = None
    if json_body is not None:
        body = json.dumps(json_body, separators=(",", ":")).encode("utf-8")
        content_type = "application/json;charset=UTF-8"
    elif data is not None:
        body = urllib.parse.urlencode(data).encode()
        content_type = "application/x-www-form-urlencoded"
    req = urllib.request.Request(url, data=body, method="POST" if body else "GET")
    req.add_header("Accept", "application/json")
    if content_type:
        req.add_header("Content-Type", content_type)
    for k, v in (headers or {}).items():
        req.add_header(k, v)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            raw = resp.read()
            status = resp.status
    except urllib.error.HTTPError as e:
        raw = e.read()
        status = e.code
    except Exception as e:  # network down, DNS, TLS, timeout
        log("http error for %s: %s" % (url.split("?")[0], type(e).__name__))
        return 0, None
    text = raw.decode("utf-8", "replace")
    try:
        parsed = json.loads(text)
    except ValueError:
        return status, text
    # TapTap wraps every response -- success AND error -- in
    # {"data": {...}, "now": <unix>, "success": <bool>}.  Callers want the
    # payload, so unwrap here rather than in each one; an error body carries
    # its `error` / `error_description` inside `data` too, so unwrapping keeps
    # the pending/failed decision in one place.
    if isinstance(parsed, dict) and "data" in parsed and "success" in parsed:
        inner = parsed["data"]
        if isinstance(inner, dict):
            return status, inner
        return status, parsed
    return status, parsed


# --------------------------------------------------------------------------
# Device-code login.
# --------------------------------------------------------------------------

def start_device_flow():
    """POST /oauth2/v1/device/code.  Returns True if a session was created."""
    global _device_code, _user_code, _verification_uri, _verification_uri_complete
    global _login_state, _login_error, _poll_interval, _code_lifetime
    global _pending_polls

    host = AUTH_HOSTS[_is_cn]
    status, data = http_json(host + "/oauth2/v1/device/code", {
        "client_id": _client_id,
        "client_token": _client_token,
        "response_type": "device_code",
        "scope": _scope,
        "version": "1.0",
        "platform": "unity",
    })
    if status != 200 or not isinstance(data, dict):
        with _lock:
            _login_state = "failed"
            _login_error = "device_code_request_failed"
        log("device code request failed: status=%s" % status)
        broadcast_login_status()
        return False

    with _lock:
        _device_code = data.get("device_code")
        _user_code = data.get("user_code")
        # The service calls it verification_url; verification_uri is kept as a
        # fallback only because that is the RFC 8628 name and a future server
        # version might use it.
        _verification_uri = (data.get("verification_url")
                             or data.get("verification_uri")
                             or (host + "/device"))
        _verification_uri_complete = (data.get("qrcode_url")
                                      or data.get("verification_uri_complete"))
        _login_state = "pending"
        _login_error = None
        _poll_interval = data.get("interval")
        _code_lifetime = data.get("expires_in")
        _pending_polls = 0

    if not _device_code:
        # Without a device code there is nothing to poll; treating this as
        # success would leave the player waiting for a token that can never
        # arrive.
        with _lock:
            _login_state = "failed"
            _login_error = "no_device_code_in_response"
        log("device code response had no device_code; keys=%s" % sorted(data.keys()))
        broadcast_login_status()
        return False

    log("device code issued; user must open %s and enter a code" % _verification_uri)
    announce_authorisation()
    broadcast_login_status()
    # Log the response's field NAMES and the non-secret scalars only.  This is
    # what reveals a wrong request shape (a missing interval, a different token
    # endpoint) without ever writing a code or a token to stderr.
    log("device code response keys=%s interval=%r expires_in=%r" % (
        sorted(data.keys()), data.get("interval"), data.get("expires_in")))
    return True


def poll_token_once():
    """One POST /oauth2/v1/token.  Returns 'pending' | 'done' | 'failed'."""
    global _token, _token_expires, _login_state, _login_error, _pending_polls

    with _lock:
        code = _device_code
    if not code:
        return "failed"

    host = AUTH_HOSTS[_is_cn]
    status, data = http_json(host + "/oauth2/v1/token", {
        "grant_type": "device_token",
        "client_id": _client_id,
        "client_token": _client_token,
        "code": code,
        "secret_type": "hmac-sha-1",
        "version": "1.0",
        "platform": "unity",
    })
    if status == 200 and isinstance(data, dict) and data.get("access_token"):
        with _lock:
            _token = data
            _token_expires = time.time() + float(data.get("expires_in") or 0)
            _login_state = "done"
            _login_error = None
        log("token acquired")
        broadcast_login_status()
        return "done"

    # TapTap follows RFC 8628: authorization_pending means keep polling.  The
    # error field is a short machine token, never a credential, so it is safe
    # to log -- and without it there is no way to tell a wrong request shape
    # from a player who has not authorised yet.
    err = data.get("error") if isinstance(data, dict) else None
    desc = data.get("error_description") if isinstance(data, dict) else None
    if err in ("authorization_pending", "slow_down"):
        # This is the normal "player has not authorised yet" answer and it
        # arrives with HTTP 400, so the status alone must not be read as a
        # broken request.
        log("token poll: still pending (%s)" % err)
        polls = _pending_polls = _pending_polls + 1
        if polls % 10 == 1:
            announce_authorisation()
        return "pending"
    with _lock:
        _login_state = "failed"
        _login_error = err or ("token_status_%s" % status)
    log("token poll failed: status=%s error=%r desc=%r body_type=%s" % (
        status, err, desc, type(data).__name__))
    broadcast_login_status()
    return "failed"


# --------------------------------------------------------------------------
# MAC Token signing.
#
# TapTap OpenAPI does NOT accept a bearer token: every call must carry an
# Authorization header signed with the Access Token's mac_key.  Sending
# "Bearer <access_token>" gets HTTP 401, which is exactly what the first real
# login run hit.
#
# The scheme is fixed by com.taptap.sdk.net.Api (getAuthorization / mergeSign /
# sign) and matches the published documentation:
#
#     signing string = ts \n nonce \n METHOD \n uri \n host \n port \n \n
#     mac            = base64(HMAC-SHA1(mac_key, signing string))
#     Authorization  = MAC id="<kid>",ts="<ts>",nonce="<nonce>",mac="<mac>"
#
# Details that are easy to get wrong:
#   * host comes BEFORE port, and the string ends with TWO newlines -- the
#     trailing one is added unconditionally, and the empty "extra" field
#     contributes the other.
#   * uri is the path INCLUDING the query string.
#   * ts is zero-padded to 10 digits (Api.getTime uses "%010d").
#   * base64 is emitted without line wrapping (Base64.NO_WRAP).
# --------------------------------------------------------------------------

NONCE_ALPHABET = "abcdefghijklmnopqrstuvwxyz0123456789"


def signing_string(ts, nonce, method, uri, host, port):
    return "%s\n%s\n%s\n%s\n%s\n%s\n\n" % (ts, nonce, method, uri, host, port)


def mac_sign(message, mac_key):
    """base64(HMAC-SHA1(mac_key, message)) with no line wrapping."""
    digest = hmac.new(mac_key.encode("utf-8"), message.encode("utf-8"),
                      hashlib.sha1).digest()
    return base64.b64encode(digest).decode("ascii")


def mac_authorization(kid, mac_key, method, uri, host, port, ts=None,
                      nonce=None):
    """The complete Authorization header value."""
    if ts is None:
        ts = "%010d" % int(time.time())
    if nonce is None:
        nonce = "".join(random.choice(NONCE_ALPHABET) for _ in range(5))
    mac = mac_sign(signing_string(ts, nonce, method, uri, host, port), mac_key)
    return 'MAC id="%s",ts="%s",nonce="%s",mac="%s"' % (kid, ts, nonce, mac)


def _self_test():
    """The published demo vector.  A wrong signing string is the single most
    likely mistake here, so it is checked before any real request is made."""
    got = mac_sign(signing_string(
        "1618221750", "adssd", "GET",
        "/account/basic-info/v1?client_id=demo_client_id",
        "open.tapapis.cn", "443"), "demo_mac_key")
    return got == "oYWjWxKzPBbeK2xKY7+ADJKAlmE="


def fetch_profile():
    """GET the account profile signed with the MAC token.

    Two endpoints, and neither is sufficient alone:

      /account/basic-info/v1  -> openid, unionid   (no name, no avatar)
      /account/profile/v1    -> name, avatar, ...

    TDSUser.LoginTapTap puts NINE keys into its LeanCloud authData -- kid,
    access_token, token_type, mac_key, mac_algorithm from the token and openid,
    name, avatar, unionid from the profile -- and LeanCloud requires every one
    of them to be a string.  Returning as soon as one endpoint answered with an
    openid left name/avatar null, which is exactly what produced
    "The authData avatar must be string {...}".  So both are queried and merged,
    first non-empty value wins.
    """
    global _profile
    with _lock:
        token = _token
    if not token:
        return None

    kid = token.get("kid")
    mac_key = token.get("mac_key")
    if not kid or not mac_key:
        # Without these there is no way to authenticate; a bearer header would
        # only earn a 401 and hide the real cause.
        log("profile fetch skipped: token has no kid/mac_key (keys=%s)"
            % sorted(token.keys()))
        return None

    if not _self_test():
        log("MAC signing self-test FAILED; refusing to send a bad signature")
        return None

    merged = {}
    got_openid = False
    for path in ("/account/basic-info/v1", "/account/profile/v1"):
        host = API_HOSTS[_is_cn]
        uri = path + "?client_id=" + urllib.parse.quote(_client_id)
        url = host + uri
        parsed = urllib.parse.urlsplit(url)
        port = str(parsed.port or ("443" if parsed.scheme == "https" else "80"))
        headers = {
            "Authorization": mac_authorization(kid, mac_key, "GET", uri,
                                               parsed.hostname, port),
            "User-Agent": "TapTapAndroidSDK/3.30.3 phx-run",
        }
        status, data = http_json(url, None, headers)
        # http_json already unwrapped {"data": ..., "success": ...}, so `data`
        # IS the profile object; looking for a nested "data" here silently
        # discards a perfectly good response.
        if status != 200 or not isinstance(data, dict):
            err = data.get("error") if isinstance(data, dict) else None
            log("profile fetch %s -> status=%s error=%r" % (path, status, err))
            continue
        if not data.get("openid"):
            log("profile fetch %s -> no openid (keys=%s)"
                % (path, sorted(data.keys())))
            continue
        got_openid = True
        new = [k for k, v in data.items() if v not in (None, "", [], {})]
        for k in new:
            # Never let a later endpoint blank out a value an earlier one gave.
            if merged.get(k) in (None, "", [], {}):
                merged[k] = data[k]
        log("profile fetch %s -> +%s" % (path, ",".join(sorted(new)) or "nothing"))
        # All four fields authData needs are present; no reason to ask again.
        if all(merged.get(k) for k in ("openid", "unionid", "name", "avatar")):
            break

    if not got_openid:
        return None
    with _lock:
        _profile = merged
    missing = [k for k in ("openid", "unionid", "name", "avatar")
               if not merged.get(k)]
    log("profile merged: %d key(s)%s"
        % (len(merged), (", MISSING " + ",".join(missing)) if missing else ""))
    return _profile


def announce_authorisation():
    """Tells the player where to authorise.

    The device-code flow is useless if nobody can see the URL and the code, and
    the game has no UI for it.  stderr is the terminal the player launched
    phx-run from, so that is where this goes -- as a banner that cannot be
    missed, repeated on every poll so a scrolled-away terminal still shows it.
    """
    with _lock:
        url = _verification_uri
        complete = _verification_uri_complete
        user_code = _user_code
        lifetime = _code_lifetime
    if not url:
        return
    bar = "=" * 68
    sys.stderr.write(
        "\n%s\n"
        "  TapTap login: authorise this device\n"
        "  Open   : %s\n"
        "  Code   : %s\n"
        "  QR     : %s\n"
        "  Expires: %s s\n"
        "%s\n" % (bar, url, user_code or "(none)", complete or "(none)",
                  lifetime if lifetime is not None else "?", bar))
    sys.stderr.flush()


def login_status_json():
    """The device-code login state as one JSON object.

    Only fields that are safe to show are included: the verification URL and the
    short user code are what the player types, not credentials.  The device code
    itself (the secret that buys the token) is deliberately NOT part of this.
    """
    with _lock:
        state = _login_state
        url = _verification_uri or ""
        complete = _verification_uri_complete or ""
        code = _user_code or ""
        lifetime = _code_lifetime
        error = _login_error or ""
    return json.dumps({
        "state": state,
        "url": url,
        "complete": complete,
        "code": code,
        "lifetime": int(lifetime) if lifetime else 0,
        "error": error,
    }, separators=(",", ":"))


def broadcast_login_status():
    """Pushes the device-code state to the host as an unsolicited S line.

    stderr is not always in front of the player (launcher, headless box), and
    the device-code flow cannot be completed without the URL and the code.  The
    host renders the payload in its overlay login card, so this is the path that
    makes the login actually usable.  A closed stdout means the host is gone;
    the worker must not raise BrokenPipeError for that.
    """
    try:
        emit("S", login_status_json())
    except (BrokenPipeError, OSError):
        pass


def login_worker():
    """Runs the whole flow, then queues the callback replies."""
    if not start_device_flow():
        queue_login_callbacks(None)
        return
    # The service states its own polling interval and code lifetime; honouring
    # them avoids being throttled and avoids polling a code that has expired.
    interval = float(_poll_interval or 2.0)
    deadline = time.time() + float(_code_lifetime or 300.0)
    while time.time() < deadline:
        with _lock:
            if _login_state != "pending":
                break
        outcome = poll_token_once()
        if outcome == "done":
            fetch_profile()
            queue_login_callbacks(True)
            return
        if outcome == "failed":
            queue_login_callbacks(False)
            return
        time.sleep(interval)
        interval = min(interval * 1.5, 10.0)
    with _lock:
        if _login_state == "pending":
            _login_state = "failed"
            _login_error = "code_expired"
    broadcast_login_status()
    queue_login_callbacks(False)


# --------------------------------------------------------------------------
# Reply construction.
#
# BridgeCallback has exactly one method, onResult(String), and what Unity
# receives is NOT the service payload -- Bridge$3 wraps it first:
#
#     service -> callback.onResult(payload)                 [inner]
#       Bridge$3 -> Result.newInstance(true, payload, "Success", callbackId, onceTime)
#                -> callback.onResult(result.toJSON())      [what Unity sees]
#
# So every reply is a Result envelope whose `content` is a *string* holding the
# inner JSON.  C# does `new Result(args[0])` then reads `Result.content`, so the
# nesting has to be exact: envelope -> content (string) -> wrapper (string) ->
# AccessToken object.  Getting one level wrong makes Unity parse a JSON string
# as an object and silently see nothing.
#
# Envelope fields are exactly code / message / content / callbackId / onceTime.
# `callbackId` MUST be echoed verbatim from the request: Bridge$4 looks the
# callback up by it and silently drops a message whose id does not match.
# `onceTime` must also be echoed -- Bridge.registerHandler only keeps a
# persistent callback when it is false, and Bridge$4 deletes the map entry when
# it is true, so answering a registerLoginCallback with onceTime:true would kill
# every later login notification.
#
# loginCallbackCode is a bare int on the Java side (LoginWrapperBean) and C# only
# ever compares against literal `case 0` / `case 1` / `default`, so the table is
# small and has no enum to look up:
#
#     0  success  -> wrapper is AccessToken JSON        -> new AccessToken(wrapper)
#     1  cancel   -> wrapper stays Java null            -> TapError 80002 "Login Cancel"
#     2  error    -> wrapper is AccountGlobalError JSON -> code + error_description
#
# Do NOT put -1 here: -1 is a real code but it belongs to the bridge layer (a
# command that threw), not to loginCallbackCode.  The env overrides stay as a
# safety valve but now default to the verified values.
# --------------------------------------------------------------------------

def _env_int(name, default):
    try:
        return int(os.environ.get(name, default))
    except (TypeError, ValueError):
        return default


CODE_SUCCESS = _env_int("PHX_TAPSDK_CODE_SUCCESS", 0)
CODE_CANCEL = _env_int("PHX_TAPSDK_CODE_CANCEL", 1)
CODE_ERROR = _env_int("PHX_TAPSDK_CODE_ERROR", 2)


def envelope(req, content, ok=True, message=""):
    """The Result JSON that actually reaches the C# proxy.

    `message` is "" and not "Success": Result.newInstance is called with
    (success, payload, "", callbackId, onceTime) on the real Java path, and
    EngineBridge.CheckResult only inspects code/content, so a non-empty message
    is harmless but not what the SDK sends.
    """
    return {
        "code": 0 if ok else -1,
        "message": message,
        "content": content,
        "callbackId": req.get("callbackId") or "",
        "onceTime": bool(req.get("onceTime", False)),
    }


def access_token_json(token):
    """AccessToken.toJsonString(): kid, access_token, token_type, mac_key,
    mac_algorithm, scope -- in that order.

    `scope` is NOT an array and NOT comma-separated: Android emits it through
    convertSetToString(), which appends each element followed by one space and
    then trims, and C# splits it on ' ' into a HashSet.  An array would hit a
    (string) cast and collapse into an empty scope set.
    """
    scope = token.get("scope") or _scope
    if isinstance(scope, (list, tuple, set)):
        scope = " ".join(sorted(scope))
    else:
        scope = str(scope).replace(",", " ").strip()
    # Token type: the real TapTap token endpoint returns "bearer" for the
    # device-code grant even though the OpenAPI then requires MAC signing (the
    # MAC credentials are kid/mac_key, not the token_type).  AccessToken.cs
    # passes this straight through into authData, so mirror the service.
    return {
        "kid": token.get("kid"),
        "access_token": token.get("access_token"),
        "token_type": token.get("token_type") or "bearer",
        "mac_key": token.get("mac_key"),
        "mac_algorithm": token.get("mac_algorithm") or "hmac-sha-1",
        "scope": scope,
    }


def profile_json(profile):
    """Profile.toJsonString(): name, avatar, openid, unionid, email,
    email_verified.  C# Profile.cs reads exactly these six."""
    return {
        "name": profile.get("name"),
        "avatar": profile.get("avatar"),
        "openid": profile.get("openid"),
        "unionid": profile.get("unionid"),
        "email": profile.get("email"),
        "email_verified": bool(profile.get("email_verified")
                               or profile.get("emailVerified")),
    }


def login_content(code, wrapper):
    """The inner LoginWrapperBean JSON, as a *string*.

    `wrapper` is itself a JSON string (or null), so it gets escaped one more
    level by json.dumps.  LoginWrapperBean is serialised by field reflection
    into a HashMap, so key order is unspecified -- harmless, because C# reads it
    with MiniJSON into a Dictionary.
    """
    return json.dumps({"loginCallbackCode": code, "wrapper": wrapper},
                      separators=(",", ":"))


def login_wrapper_for(success):
    """(code, wrapper) for the three registerLoginCallback outcomes."""
    if success:
        with _lock:
            token = _token or {}
        return CODE_SUCCESS, json.dumps(access_token_json(token),
                                        separators=(",", ":"))
    if success is None:
        # onLoginCancel(): LoginWrapperBean(1) leaves wrapper as Java null.
        return CODE_CANCEL, None
    # onLoginError(AccountGlobalError): keys are code / msg / error /
    # error_description.  The values come from the server; these describe the
    # shape so C# can parse a code and show something.
    with _lock:
        err = _login_error or "login_failed"
    return CODE_ERROR, json.dumps({
        "code": 80003,
        "msg": "login failed",
        "error": err,
        "error_description": "TapTap login did not complete",
    }, separators=(",", ":"))


def queue_login_callbacks(success):
    """Answers every pending registerLoginCallback proxy, once.

    Each registered proxy keeps its own request, because the envelope has to
    carry that request's callbackId and onceTime.
    """
    with _lock:
        entries = list(_login_callbacks)
        del _login_callbacks[:]
    code, wrapper = login_wrapper_for(success)
    content = login_content(code, wrapper)
    for rid, req in entries:
        with _lock:
            _ready.append((rid, json.dumps(envelope(req, content),
                                           separators=(",", ":"))))
    log("queued login callback for %d proxy id(s): success=%r code=%d" % (
        len(entries), success, code))


def emit_anti_event(code, description, remaining=0):
    """Queue an AntiAddiction callback event for every registered listener."""
    with _lock:
        entries = list(_anti_callbacks)
    content = json.dumps({
        "code": code,
        "extras": {"description": description, "remaining_time": remaining},
    }, separators=(",", ":"))
    for rid, req in entries:
        with _lock:
            _ready.append((rid, json.dumps(envelope(req, content),
                                           separators=(",", ":"))))
    log("queued anti-addiction event code=%d listeners=%d" % (code, len(entries)))


def _anti_heartbeat(session_id, user_id, anti_token):
    uri = "/anti-addiction/v2/heartbeat?" + urllib.parse.urlencode({
        "client_id": _client_id,
        "user_identifier": user_id,
    })
    status, data = http_json(
        ANTI_HOST + uri,
        headers={
            "X-TAP-Anti-Addiction-Token": anti_token,
            "Accept-Language": "zh-cn",
            "User-Agent": "Version=3.30.3&Platform=Android",
        },
        json_body={"session_id": session_id},
    )
    if status != 200 or not isinstance(data, dict):
        return None
    rem = data.get("remain_time")
    return int(rem) if isinstance(rem, (int, float)) else None


def _anti_worker(gen, user_id):
    global _anti_running, _anti_token, _anti_age, _anti_remaining, _anti_session_id, _anti_hb_interval
    global _login_state
    try:
        with _lock:
            token = _token
            login_state = _login_state
        if not token:
            if login_state == "none" or login_state == "failed":
                if not start_device_flow():
                    emit_anti_event(1000, "TapTap authorization cancelled")
                    return
                interval = float(_poll_interval or 2.0)
                deadline = time.time() + float(_code_lifetime or 300.0)
                while time.time() < deadline:
                    with _lock:
                        if _anti_gen != gen or _login_state != "pending":
                            return
                    outcome = poll_token_once()
                    if outcome == "done":
                        fetch_profile()
                        queue_login_callbacks(True)
                        break
                    if outcome == "failed":
                        queue_login_callbacks(False)
                        emit_anti_event(1000, "TapTap authorization failed")
                        return
                    time.sleep(interval)
                    interval = min(interval * 1.5, 10.0)
            else:
                # Login already pending on login_worker; wait for it.
                deadline = time.time() + 310.0
                while time.time() < deadline:
                    with _lock:
                        if _anti_gen != gen:
                            return
                        if _login_state == "done":
                            break
                        if _login_state == "failed":
                            emit_anti_event(1000, "TapTap authorization failed")
                            return
                    time.sleep(0.5)

        with _lock:
            if _anti_gen != gen:
                return
            token = _token
        if not token or not token.get("kid") or not token.get("mac_key") or not _self_test():
            emit_anti_event(1200, "TapTap token unavailable")
            return

        uid = user_id or ((_profile or {}).get("openid") or "phx-user")
        ident_uri = "/real-name/v2/anti-addiction-token-taptap?" + urllib.parse.urlencode({
            "client_id": _client_id,
            "user_identifier": uid,
        })
        parsed = urllib.parse.urlsplit(ANTI_HOST + ident_uri)
        status, ident = http_json(ANTI_HOST + ident_uri, headers={
            "Authorization": mac_authorization(
                token["kid"], token["mac_key"], "GET", ident_uri,
                parsed.hostname, "443"),
            "Accept-Language": "zh-cn",
            "User-Agent": "AntiAddictionAndroidSDK/3.30.3 phx-run",
        })
        if status != 200 or not isinstance(ident, dict) or ident.get("status") != "pass" or not ident.get("anti_addiction_token"):
            log("anti-addiction identify failed: status=%s" % status)
            emit_anti_event(1200, "real-name verification incomplete")
            return

        anti_token = ident["anti_addiction_token"]
        cfg_uri = "/anti-addiction/v2/get-config-by-token?platform=android&" + urllib.parse.urlencode({
            "client_id": _client_id,
            "user_identifier": uid,
        })
        status, cfg = http_json(ANTI_HOST + cfg_uri, headers={
            "X-TAP-Anti-Addiction-Token": anti_token,
            "Accept-Language": "zh-cn",
            "User-Agent": "Version=3.30.3&Platform=Android",
        })
        if status != 200 or not isinstance(cfg, dict):
            emit_anti_event(1200, "anti-addiction policy unavailable")
            return

        rating = cfg.get("content_rating_check") or {}
        real_name = cfg.get("real_name") or {}
        policy = cfg.get("anti_addiction") or {}
        if rating.get("allow") is not True:
            emit_anti_event(1200, "account not permitted by content rating")
            return

        raw_age = real_name.get("age_limit")
        if real_name.get("is_adult") is True and (raw_age is None or raw_age < 18):
            raw_age = 18
        age = int(raw_age) if isinstance(raw_age, (int, float)) and raw_age >= 0 else -1
        if age > 18:
            age = 18
        session_id = "".join(random.choice(NONCE_ALPHABET) for _ in range(24))
        rem = _anti_heartbeat(session_id, uid, anti_token)
        if rem is None or rem <= 0:
            emit_anti_event(1050, "remaining playtime exhausted", 0)
            return

        hb_sec = policy.get("policy_heartbeat_interval") or 60
        hb_sec = max(5, min(int(hb_sec), 300))
        with _lock:
            if _anti_gen != gen:
                return
            _anti_token = anti_token
            _anti_age = age
            _anti_remaining = rem
            _anti_session_id = session_id
            _anti_hb_interval = hb_sec
            _anti_running = False
        emit_anti_event(500, "verified", rem)

        while True:
            time.sleep(hb_sec)
            with _lock:
                if _anti_gen != gen or not _anti_token:
                    return
            next_rem = _anti_heartbeat(session_id, uid, anti_token)
            if next_rem is None:
                emit_anti_event(1200, "heartbeat failed", 0)
                return
            with _lock:
                _anti_remaining = next_rem
            if next_rem <= 0:
                emit_anti_event(1050, "remaining playtime exhausted", 0)
                return
    finally:
        with _lock:
            if _anti_gen == gen:
                _anti_running = False


def start_anti_addiction(user_id):
    global _anti_gen, _anti_running, _anti_user_id
    with _lock:
        if _anti_running:
            return
        _anti_gen += 1
        gen = _anti_gen
        _anti_running = True
        _anti_user_id = user_id
    threading.Thread(target=_anti_worker, args=(gen, user_id), daemon=True).start()


# --------------------------------------------------------------------------
# Request dispatch.
# --------------------------------------------------------------------------

def handle(req_id, req):
    """Handles one bridge request.  Returns a reply payload or None."""
    # `global` must precede every read of these names: Python treats a name as
    # local to the whole function once it is assigned anywhere in it, so a
    # declaration inside the initWithConfig branch would make the reads above
    # raise UnboundLocalError.
    global _client_id, _client_token, _is_cn, _scope, _token, _profile
    global _login_state, _device_code

    method = req.get("method") or ""
    args_raw = req.get("args") or ""
    try:
        args = json.loads(args_raw) if args_raw else {}
    except ValueError:
        args = {}

    log("request id=%s method=%s" % (req_id, method))

    # --- configuration -----------------------------------------------------
    if method == "initWithConfig":
        cfg_raw = args.get("initWithConfig") or "{}"
        try:
            cfg = json.loads(cfg_raw) if isinstance(cfg_raw, str) else cfg_raw
        except ValueError:
            cfg = {}
        with _lock:
            _client_id = cfg.get("clientID") or _client_id
            _client_token = cfg.get("clientToken") or _client_token
            _is_cn = bool(cfg.get("isCN", _is_cn))
        log("configured client_id=%s isCN=%s" % (_client_id, _is_cn))
        return None  # callback:false in every observed run

    if method == "initWithClientID":
        with _lock:
            if args.get("clientID"):
                _client_id = args["clientID"]
        return None

    # --- calls with no reply ----------------------------------------------
    if method in ("setXUA", "setUnityVersion", "changeConfig", "enterGame", "leaveGame"):
        return None

    # --- anti-addiction (TapAntiAddictionService) -------------------------
    if method == "init":
        if args.get("gameIdentifier"):
            with _lock:
                _client_id = args["gameIdentifier"]
        if "useAgeRange" in args:
            with _lock:
                globals()["_anti_use_age_range"] = bool(args["useAgeRange"])
        return None

    if method == "setAntiAddictionCallback":
        with _lock:
            _anti_callbacks.append((req_id, req))
        log("anti-addiction callback registered (id=%s)" % req_id)
        return None

    if method in ("startupWithTapTap", "startup"):
        uid = args.get("startupWithTapTap") or args.get("userIdentifier") or ""
        start_anti_addiction(uid)
        return None

    if method == "getCurrentToken":
        with _lock:
            tok = _anti_token
        return envelope(req, json.dumps({"token": tok}, separators=(",", ":")))

    if method == "getCurrentUserAgeLimit":
        with _lock:
            age = _anti_age
        return envelope(req, json.dumps({"ageLimit": age}, separators=(",", ":")))

    if method == "getCurrentUserRemainTime":
        with _lock:
            rem = _anti_remaining
        return envelope(req, json.dumps({"remainTime": rem}, separators=(",", ":")))

    # --- the login flow ---------------------------------------------------
    if method == "registerLoginCallback":
        with _lock:
            _login_callbacks.append((req_id, req))
        if _login_state == "done":
            queue_login_callbacks(True)
        elif _login_state == "failed":
            queue_login_callbacks(False)
        else:
            log("login callback registered; waiting for the player to authorise")
        return None

    if method == "startTapLogin":
        perms = args.get("permissions") or []
        if isinstance(perms, list) and perms:
            with _lock:
                _scope = " ".join(perms)
        if _login_state == "none":
            with _lock:
                _login_state = "pending"
                _login_error = None
            threading.Thread(target=login_worker, daemon=True).start()
            broadcast_login_status()
        else:
            log("login already in progress (state=%s)" % _login_state)
            # Re-announce: the player may have dismissed the card on the host
            # side, and tapping "TapTap 登录" again in the game is the natural
            # way to bring it back.
            broadcast_login_status()
        return None

    if method == "logout":
        with _lock:
            _token = None
            _profile = None
            _login_state = "none"
            _device_code = None
            globals()["_anti_gen"] += 1
            globals()["_anti_running"] = False
            globals()["_anti_token"] = ""
            globals()["_anti_age"] = -1
            globals()["_anti_remaining"] = 0
        broadcast_login_status()
        return None

    # --- queries that need a reply ---------------------------------------
    #
    # The three shapes differ, and mixing them up is easy:
    #   currentAccessToken                  -> bare AccessToken JSON in content
    #   currentProfile                      -> bare Profile JSON in content
    #   fetchProfileForCurrentAccessToken   -> LoginWrapperBean (code 0 / 1)
    #
    # When there is no token / profile, Android passes Java null, so content is
    # null; C# CheckResult then fails and raises ERROR_CODE_BRIDGE_EXECUTE
    # (80080).  That is the correct "not logged in" answer -- sending a reply
    # full of nulls would parse as a token with empty fields instead.
    #
    # TDSUser.LoginTapTap builds its LeanCloud authData from BOTH of the first
    # two replies, so a missing openid/unionid/name/avatar there silently turns
    # into nulls inside authData.  That is worth a loud log line rather than a
    # mystery "authData" error on the game side.
    if method == "currentAccessToken":
        with _lock:
            token = _token
        content = (json.dumps(access_token_json(token), separators=(",", ":"))
                   if token else None)
        return envelope(req, content)

    if method == "currentProfile":
        with _lock:
            profile = _profile
        if profile is None and _token is not None:
            profile = fetch_profile()
        if profile:
            missing = [k for k in ("openid", "unionid", "name", "avatar")
                       if not profile.get(k)]
            if missing:
                log("WARNING currentProfile is missing %s; TDSUser.LoginTapTap "
                    "puts those in authData and LeanCloud will reject them"
                    % ",".join(missing))
        content = (json.dumps(profile_json(profile), separators=(",", ":"))
                   if profile else None)
        return envelope(req, content)

    if method == "fetchProfileForCurrentAccessToken":
        with _lock:
            logged_in = _token is not None
        if not logged_in:
            return envelope(req, None)
        profile = fetch_profile()
        if profile is None:
            # TDSLoginServiceImpl$2.onError: LoginWrapperBean(message, 1) --
            # code 1 is error here, and wrapper is the raw message string.
            return envelope(req, login_content(
                1, "TapSDK fetchProfile Failed!"))
        return envelope(req, login_content(
            CODE_SUCCESS,
            json.dumps(profile_json(profile), separators=(",", ":"))))

    log("unhandled method=%s (no reply)" % method)
    return None


# --------------------------------------------------------------------------
# Protocol loop.
# --------------------------------------------------------------------------

def emit(kind, *parts):
    line = " ".join((kind,) + parts) + "\n"
    with _emit_lock:
        sys.stdout.write(line)
        sys.stdout.flush()


def main():
    log("helper started (python %s)" % sys.version.split()[0])
    for line in sys.stdin:
        line = line.rstrip("\n")
        if not line:
            continue
        kind = line[0]

        if kind == "R":
            rest = line[2:]
            sp = rest.find(" ")
            if sp < 0:
                continue
            try:
                req_id = int(rest[:sp])
            except ValueError:
                continue
            try:
                req = json.loads(rest[sp + 1:])
            except ValueError:
                log("request id=%s has malformed JSON; ignoring" % req_id)
                continue
            try:
                reply = handle(req_id, req)
            except Exception as e:
                log("handler raised %s for id=%s" % (type(e).__name__, req_id))
                reply = None
            if reply is not None:
                emit("K", str(req_id),
                     json.dumps(reply, separators=(",", ":")))

        elif kind == "P":
            with _lock:
                pending = _ready[:]
                del _ready[:]
            if not pending:
                emit("Z")
            for rid, payload in pending:
                emit("K", str(rid), payload)

    log("stdin closed; exiting")


if __name__ == "__main__":
    # Closing the game kills this helper while it is blocked reading stdin, which
    # otherwise prints a KeyboardInterrupt traceback on every normal quit.  A
    # broken stdout pipe means the host is already gone, so there is nobody left
    # to tell.  Both are ordinary shutdowns, not errors.
    try:
        main()
    except (KeyboardInterrupt, BrokenPipeError):
        sys.exit(0)
