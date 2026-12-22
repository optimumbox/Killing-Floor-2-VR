import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

import friends
import workshop_loadout as loadout


class FoveationSettingsTest(unittest.TestCase):
    def driver(self, **values):
        return dict({"role": "driver", "native_adapter": True, "log": str(Path(tempfile.gettempdir()) / "kf2vr-test" / "game.log")}, **values)

    def test_environment_carries_foveated_dlss_and_eye_mask(self):
        env = friends.role_environment({}, self.driver(dlss="dlaa", foveated_dlss=True, foveated_dlss_crop=60,
                                                       eye_mask=True))
        self.assertEqual(("1", "60", "1"),
                         (env["KF2VR_DLSS_FOVEA"], env["KF2VR_DLSS_FOVEA_CROP"], env["KF2VR_EYE_MASK"]))

    def test_off_by_default_and_fovea_needs_dlss(self):
        env = friends.role_environment({"KF2VR_DLSS_FOVEA": "1", "KF2VR_EYE_MASK": "1"}, self.driver())
        self.assertNotIn("KF2VR_DLSS_FOVEA", env)
        self.assertNotIn("KF2VR_EYE_MASK", env)
        env = friends.role_environment({}, self.driver(dlss="off", foveated_dlss=True))
        self.assertNotIn("KF2VR_DLSS_FOVEA", env)

    def test_values_are_saved_and_clamped(self):
        values = loadout._vrs_values(SimpleNamespace(foveated_dlss=True, foveated_dlss_crop=95, eye_mask=True))
        self.assertEqual((True, loadout.FOVEA_DEFAULT_CROP, True),
                         (values["foveated_dlss"], values["foveated_dlss_crop"], values["eye_mask"]))
        self.assertEqual(40, loadout._vrs_values(SimpleNamespace(foveated_dlss_crop=40))["foveated_dlss_crop"])

    def test_quad_views(self):
        env = friends.role_environment({}, self.driver(quad_views=True, quad_views_size=40))
        self.assertEqual(("1", "40"), (env["KF2VR_QUAD_VIEWS"], env["KF2VR_QUAD_VIEWS_SIZE"]))
        env = friends.role_environment({"KF2VR_QUAD_VIEWS": "1"}, self.driver())
        self.assertNotIn("KF2VR_QUAD_VIEWS", env)
        values = loadout._vrs_values(SimpleNamespace(quad_views=True, quad_views_size=20))
        self.assertEqual((True, loadout.QUAD_DEFAULT_SIZE), (values["quad_views"], values["quad_views_size"]))


if __name__ == "__main__":
    unittest.main()
