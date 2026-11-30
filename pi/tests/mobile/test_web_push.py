from contextlib import ExitStack
from pathlib import Path
import secrets
import sys
import tempfile
import unittest
from unittest.mock import patch

import http_ece
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec
from requests import Response

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "mobile"))
import web_push


class PanelPushTest(unittest.TestCase):
    def test_persistent_key_encrypted_delivery_and_expiry(self):
        with tempfile.TemporaryDirectory() as tmp, ExitStack() as cleanup:
            directory = Path(tmp)
            public = web_push.initialize(directory)
            self.assertEqual(public, web_push.initialize(directory))
            db = web_push.database(directory)
            cleanup.callback(db.close)
            recipient = ec.generate_private_key(ec.SECP256R1())
            public_bytes = recipient.public_key().public_bytes(
                serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)
            auth = secrets.token_bytes(16)
            address = "https://fcm.googleapis.com/fcm/send/test"
            subscription = {"endpoint": address, "keys": {"p256dh": web_push.encode(public_bytes),
                                                          "auth": web_push.encode(auth)}}
            subject = "https://example.test/"
            web_push.register(db, subscription)
            web_push.register(db, subscription)
            self.assertEqual(db.execute("SELECT count(*) FROM devices").fetchone()[0], 1)
            message = "0x30DE 전투 거부"
            response = Response()
            response.status_code = 201
            with patch("requests.sessions.Session.send", return_value=response) as send:
                self.assertEqual(web_push.deliver(db, message, subject), 0)
                request = send.call_args.args[0]
                self.assertEqual(request.url, address)
                self.assertIn(public, request.headers["Authorization"])
                self.assertEqual(http_ece.decrypt(request.body, private_key=recipient,
                                                  auth_secret=auth).decode(), message)
                response.status_code = 410
                response._content = b"gone"
                self.assertEqual(web_push.deliver(db, message, subject, address), 3)
                self.assertEqual(db.execute("SELECT count(*) FROM devices").fetchone()[0], 0)

    def test_registration_requires_a_chrome_push_service(self):
        with self.assertRaises(ValueError):
            web_push.chrome_endpoint("https://other.example/fcm/send/test")


if __name__ == "__main__":
    unittest.main()
