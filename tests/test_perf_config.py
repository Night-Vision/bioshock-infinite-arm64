import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parent.parent / "scripts" / "apply_perf_config.py"


SAMPLE_INI = (
    "[Engine.Engine]\r\n"
    "bSmoothFrameRate=TRUE\r\n"
    "\r\n"
    "[SystemSettings]\r\n"
    "UseHighQualityBloom=True\r\n"
    "UseHighQualityLightShaftRendering=True\r\n"
    "HDAOHighQuality=True\r\n"
    "UseHalfResAmbientShadows=False\r\n"
    "DynamicShadowsLevel=2\r\n"
    "TextureDetailLevel=4\r\n"
    "AmbientOcclusionLevel=2\r\n"
    "LODDistanceBiasLevel=4\r\n"
    "MassiveLODDistanceBias=0.100000\r\n"
    "StaticMeshLODDistanceBias=0.100000\r\n"
    "SkeletalMeshLODDistanceBias=0.100000\r\n"
    "ParticleSystemLODDistanceBias=0.100000\r\n"
    "CullDistanceBias=0.100000\r\n"
    "TextureFilteringLevel=3\r\n"
    "ShadowFilterQualityBias=1\r\n"
    "MaxAnisotropy=16\r\n"
    "MaxPerObjectShadowResolution=2048\r\n"
    "UnbuiltNumWholeSceneDynamicShadowCascades=3\r\n"
    "ResX=1710\r\n"
    "ResY=1112\r\n"
)


def run_cli(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run([sys.executable, str(SCRIPT), *args], capture_output=True, text=True)


class TestPerfConfig(unittest.TestCase):
    def test_apply_check_idempotent_and_restore(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tmp_path = Path(td)
            ini = tmp_path / "XEngine.ini"
            ini.write_bytes(SAMPLE_INI.encode("utf-8"))

            r = run_cli("--check", "--ini", str(ini))
            self.assertEqual(r.returncode, 1, r.stdout + r.stderr)

            r = run_cli("--apply", "--ini", str(ini))
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            bak = tmp_path / "XEngine.ini.bak"
            self.assertTrue(bak.is_file())
            self.assertEqual(bak.read_bytes(), SAMPLE_INI.encode("utf-8"))

            raw = ini.read_bytes()
            self.assertIn(b"\r\n", raw)
            text = raw.decode("utf-8")
            self.assertIn("HDAOHighQuality=False", text)
            self.assertIn("UseHalfResAmbientShadows=True", text)
            self.assertIn("LODDistanceBiasLevel=2", text)
            self.assertIn("UnbuiltNumWholeSceneDynamicShadowCascades=2", text)
            self.assertIn("TextureDetailLevel=4", text)
            self.assertIn("ResX=1710", text)

            r = run_cli("--check", "--ini", str(ini))
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            r = run_cli("--apply", "--ini", str(ini))
            self.assertEqual(r.returncode, 0)
            self.assertIn("already applied", r.stdout)

            r = run_cli("--restore", "--ini", str(ini))
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertEqual(ini.read_bytes(), SAMPLE_INI.encode("utf-8"))

    def test_missing_ini_is_noop(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            missing = Path(td) / "XEngine.ini"
            r = run_cli("--apply", "--ini", str(missing))
            self.assertEqual(r.returncode, 0)
            self.assertFalse(missing.exists())


if __name__ == "__main__":
    unittest.main()
