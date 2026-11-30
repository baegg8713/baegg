"""Web Push key and Android Chrome subscriptions for one Pi panel."""
import base64
from contextlib import closing
import json
from pathlib import Path
import re
import sqlite3
import sys
from urllib.parse import urlsplit

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec
from pywebpush import WebPushException, webpush


def encode(data):
    return base64.urlsafe_b64encode(data).rstrip(b"=").decode("ascii")


def decode(value):
    if not isinstance(value, str) or not re.fullmatch(r"[a-zA-Z0-9_-]+", value):
        raise ValueError("구독 키 형식 오류")
    return base64.b64decode(value + "=" * (-len(value) % 4), altchars=b"-_", validate=True)


def database(directory):
    db = sqlite3.connect(directory / "webpush.sqlite3", timeout=3)
    db.execute("CREATE TABLE IF NOT EXISTS keys (id INTEGER PRIMARY KEY, pem BLOB NOT NULL)")
    db.execute("CREATE TABLE IF NOT EXISTS devices (endpoint TEXT PRIMARY KEY, subscription TEXT NOT NULL)")
    return db


def initialize(directory):
    with closing(database(directory)) as db, db:
        db.execute("BEGIN IMMEDIATE")
        row = db.execute("SELECT pem FROM keys WHERE id=1").fetchone()
        if row:
            key = serialization.load_pem_private_key(row[0], None)
        else:
            key = ec.generate_private_key(ec.SECP256R1())
            pem = key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                                    serialization.NoEncryption())
            db.execute("INSERT INTO keys VALUES (1, ?)", (pem,))
    return encode(key.public_key().public_bytes(serialization.Encoding.X962,
                                                 serialization.PublicFormat.UncompressedPoint))


def chrome_endpoint(endpoint):
    url = urlsplit(endpoint)
    if (url.scheme != "https" or url.netloc != "fcm.googleapis.com" or url.fragment or
            not url.path.startswith(("/fcm/send/", "/wp/"))):
        raise ValueError("Android Chrome 푸시 주소를 확인하세요.")
    return endpoint


def register(db, sub):
    endpoint = chrome_endpoint(sub["endpoint"])
    keys = sub["keys"]
    ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), decode(keys["p256dh"]))
    if len(decode(keys["auth"])) != 16:
        raise ValueError("구독 인증 키 길이 오류")
    clean = json.dumps({"endpoint": endpoint, "keys": {"p256dh": keys["p256dh"], "auth": keys["auth"]}})
    with db:
        db.execute("INSERT OR REPLACE INTO devices VALUES (?, ?)", (endpoint, clean))


def deliver(db, message, subject, endpoint=None):
    from py_vapid import Vapid02
    row = db.execute("SELECT pem FROM keys WHERE id=1").fetchone()
    if not row:
        raise RuntimeError("푸시 키 설정이 필요합니다.")
    vapid = Vapid02.from_pem(row[0])
    rows = db.execute("SELECT endpoint, subscription FROM devices").fetchall() if endpoint is None else \
        db.execute("SELECT endpoint, subscription FROM devices WHERE endpoint=?", (chrome_endpoint(endpoint),)).fetchall()
    if endpoint is not None and not rows:
        return 3
    failed = False
    for address, sub in rows:
        try:
            webpush(subscription_info=json.loads(sub), data=message, vapid_private_key=vapid,
                    vapid_claims={"sub": subject.rstrip("/")}, timeout=6,
                    ttl=300, headers={"Urgency": "high"})
        except WebPushException as error:
            if error.response is not None and error.response.status_code in (404, 410):
                with db:
                    db.execute("DELETE FROM devices WHERE endpoint=? AND subscription=?", (address, sub))
                if endpoint is not None:
                    return 3
            else:
                failed = True
        except OSError:
            failed = True
    return 1 if failed else 0


def main():
    directory = Path(sys.argv[1])
    action = sys.argv[2]
    body = sys.stdin.read()
    subject = json.loads((directory / "mobile.json").read_text())["panel_url"]
    with closing(database(directory)) as db, db:
        if action == "subscribe":
            register(db, json.loads(body))
        elif action == "unsubscribe":
            db.execute("DELETE FROM devices WHERE endpoint=?", (chrome_endpoint(json.loads(body)["endpoint"]),))
        elif action == "test":
            return deliver(db, "테스트 알림이 도착했습니다.", subject, json.loads(body)["endpoint"])
        elif action == "send":
            return deliver(db, body, subject)
        else:
            return 1
    return 0


if __name__ == "__main__":
    import os
    os.umask(0o077)
    try:
        sys.exit(main())
    except (KeyError, TypeError, ValueError):
        sys.exit(2)
