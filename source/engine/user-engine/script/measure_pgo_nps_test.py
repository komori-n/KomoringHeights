import unittest

import measure_pgo_nps as target


class IsTooShortTest(unittest.TestCase):
    def test_short_median_is_too_short(self):
        self.assertTrue(target.is_too_short([0.028, 0.03, 0.9], 0.5))

    def test_long_median_is_kept(self):
        self.assertFalse(target.is_too_short([0.6, 1.0, 0.01], 0.5))

    def test_boundary_is_kept(self):
        self.assertFalse(target.is_too_short([0.5], 0.5))


if __name__ == "__main__":
    unittest.main()
