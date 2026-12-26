#!/usr/bin/env python3
import unittest

import sign_shogidroid2_apk as signer
from build_shogidroid2_apk import DEFAULT_PACKAGE, BuildError

BADGING = f"""package: name='{DEFAULT_PACKAGE}' versionCode='2000004' versionName='2.0.0-rc.4' platformBuildVersionName='16'
minSdkVersion:'24'
native-code: 'arm64-v8a'
"""
VERIFICATION = f"""Verifies
Number of signers: 1
Signer #1 certificate DN: CN=KomoringHeights
Signer #1 certificate SHA-256 digest: {"0a" * 32}
"""


class CheckBadgingTest(unittest.TestCase):
    def test_accepts_matching_apk(self) -> None:
        signer.check_badging(BADGING, "2.0.0-rc.4")

    def test_rejects_mismatch(self) -> None:
        for version, badging in (
            ("2.0.0", BADGING),
            ("2.0.0-rc.4", BADGING.replace(DEFAULT_PACKAGE, "com.example.kh")),
            ("2.0.0-rc.4", BADGING.replace("2000004", "2000003")),
            ("2.0.0-rc.4", BADGING.replace("'arm64-v8a'", "'arm64-v8a' 'x86_64'")),
            ("2.0.0-rc.4", BADGING + "application-debuggable\n"),
            ("2.0.0-rc.4", ""),
        ):
            with self.subTest(version=version, badging=badging), self.assertRaises(BuildError):
                signer.check_badging(badging, version)


class CertificateTest(unittest.TestCase):
    def test_returns_digest(self) -> None:
        self.assertEqual(signer.certificate_sha256(VERIFICATION), ":".join(["0A"] * 32))

    def test_rejects_debug_key_and_multiple_signers(self) -> None:
        for verification in (
            VERIFICATION.replace("CN=KomoringHeights", "C=US, O=Android, CN=Android Debug"),
            VERIFICATION.replace("signers: 1", "signers: 2"),
            "Verifies\n",
        ):
            with self.subTest(verification=verification), self.assertRaises(BuildError):
                signer.certificate_sha256(verification)


if __name__ == "__main__":
    unittest.main()
