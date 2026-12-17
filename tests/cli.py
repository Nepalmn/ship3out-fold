#!/usr/bin/env python3
"""Exercise the public launcher without requiring an installed game or display."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

GAME = Path(sys.argv.pop(1)).resolve()


class CliTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.profile = self.root / 'lab'
        self.env = dict(os.environ, HOME=tmp.name, XDG_CONFIG_HOME=str(self.root / 'config'),
                        XDG_DATA_HOME=str(self.root / 'data'))

    def launch(self, *args, status=0):
        result = subprocess.run([GAME, *args], cwd=self.root, env=self.env,
                                capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, status, (args, result.stdout, result.stderr))
        return result

    def settings(self, *args):
        text = self.launch('--print-config', *args).stdout
        return dict(line.split(' = ', 1) for line in text.splitlines() if ' = ' in line)

    def test_import_conflicts_before_opening_files(self):
        for action in [('--disc-image', 'play.chd'), ('--replay', 'run.dmo'),
                       ('--list-gpu-adapters',), ('--print-config',), ('--isolated',)]:
            for args in [('--import', 'game.chd', *action), (*action, '--import', 'game.chd')]:
                with self.subTest(args=args):
                    err = self.launch('--data-dir', self.profile, *args, status=2).stderr
                    self.assertIn('import', err)
                    self.assertFalse(self.profile.exists())

    def test_cli_excludes_file_only_spellings(self):
        for arg in ['--window-scale=free', '--window-scale=2x', '--draw-distance=all',
                    '--view=goose', '--resolution=4', '--downsample=2', '--resolution=33x',
                    '--c-resolution=4', '--c-resolution=17x', '--c-resolution=0x', '--c-resolution=auto',
                    '--aspect=off', '--c-color=truecolor', '--color=on', '--overlay=dev',
                    '--music=yes', '--turbo=false', '--skip-movies=1', '--sim-rate=2',
                    '--quiet', '-q']:
            with self.subTest(arg=arg):
                self.launch('--no-config', '--print-config', arg, status=2)
        cfg = self.root / 'settings.cfg'
        cfg.write_text('r-resolution = 4\nr-draw-distance = all\nmusic = yes\n')
        settings = self.settings('--config', cfg)
        self.assertEqual(settings['r-resolution'], '4x')
        self.assertEqual(settings['r-draw-distance'], 'full')
        self.assertEqual(settings['music'], 'on')

    def test_profile_and_isolation(self):
        self.profile.mkdir()
        cfg = self.profile / 'ship3out.cfg'
        cfg.write_text('c-fps = 144\nmusic = off\n')
        normal = self.settings('--data-dir', self.profile, '--renderer', 'classic')
        self.assertEqual(normal['config'], str(cfg))
        self.assertEqual(normal['c-fps'], '144')
        self.assertEqual(normal['save-settings'], 'on')
        combined = self.settings('--isolated', '--data-dir', self.profile)
        self.assertEqual(combined['music'], self.settings('--isolated')['music'])
        self.assertEqual(combined['save-settings'], 'off')
        self.assertEqual(combined['screenshot-dir'], str(self.profile / 'screenshots'))
        self.assertEqual(list(self.profile.iterdir()), [cfg])

    def test_order_and_renderer(self):
        overrides = ['--fps', '144', '--sim-rate=8x', '--window-scale', '2', '--screen-y', '-16']
        preset = ['--preset', 'improved']
        a = self.settings('--no-config', *preset, *overrides)
        self.assertEqual(a, self.settings(*overrides, *preset, '--no-config'))
        self.assertEqual((a['view'], a['c-fps'], a['c-sim-steps']), ('classic', '144', '8'))
        self.assertEqual(a['screen-y'], '-16')
        r = self.settings('--renderer', 'remastered', '--resolution=32x', '--downsample', '2x')
        self.assertEqual((r['r-resolution'], r['r-box']), ('32x', '2x'))

    def test_resolution_per_renderer(self):
        cfg = self.root / 'settings.cfg'
        cfg.write_text('c-resolution = 4x\nr-resolution = 8x\n')
        native = self.settings('--config', cfg, '--renderer', 'classic', '--c-resolution', '1x')
        self.assertEqual((native['c-preset'], native['c-resolution'], native['r-resolution']), ('classic', '1x', '8x'))
        dual = self.settings('--config', cfg, '--view', 'c,r', '--resolution=32x')
        self.assertEqual((dual['c-preset'], dual['c-resolution'], dual['r-resolution']), ('custom', '4x', '32x'))
        high = self.settings('--c-resolution=16x', '--preset', 'improved')
        self.assertEqual((high['c-preset'], high['c-resolution']), ('custom', '16x'))

    def test_draw_distance_per_renderer(self):
        cfg = self.root / 'settings.cfg'
        cfg.write_text('r-draw-distance = original\n')
        classic = self.settings('--config', cfg, '--preset', 'classic', '--draw-distance', 'full')
        self.assertEqual((classic['c-preset'], classic['c-draw-distance']), ('custom', 'full'))
        self.assertEqual(classic['r-draw-distance'], 'original')
        dual = self.settings('--config', cfg, '--view', 'c,r', '--draw-distance', 'full')
        self.assertEqual((dual['c-draw-distance'], dual['r-draw-distance']), ('full', 'full'))
        legacy = self.settings('--config', cfg, '--view', 'l,r', '--draw-distance', 'full')
        self.assertEqual((legacy['c-draw-distance'], legacy['r-draw-distance']), ('original', 'full'))
        self.launch('--print-config', '--view', 'l', '--draw-distance', 'full', status=2)

    def test_invalid_combinations_and_counts(self):
        for args in [('--view', 'classic', '--resolution', '2x'), ('--compare', 'off'),
                     ('--preset', 'improved', '--renderer', 'remastered'),
                     ('--record', 'out', '--record-legacy', 'out'), ('--no-verify',),
                     ('--config', '--fullscreen'), ('--frames', '0'), ('--frames', '9ms'),
                     ('--screenshot-at', '1,4-2'), ('--screenshot-at', '4294967296')]:
            with self.subTest(args=args):
                self.launch('--print-config', *args, status=2)

    def test_race_view_controls(self):
        for view in ('e', 'l', 'c', 'r', 'l,c', 'c,r', 'e,r', 'e,l,c,r', 'r,c,l,e'):
            with self.subTest(view=view):
                cfg = self.settings('--view', view, '--director-camera', 'on', '--hud', 'off')
                self.assertEqual((cfg['director-camera'], cfg['hud']), ('on', 'off'))

    def test_view_constraints_before_activation(self):
        for args in [('--sim-rate', '2x'),
                     ('--compare', 'off', '--record', 'out.dmo', '--sim-rate', '2x')]:
            with self.subTest(args=args):
                command = ['--data-dir', self.profile, '--view', 'l,c', *args]
                error = self.launch(*command, status=2).stderr
                self.assertIn('solo game view', error)
                self.assertEqual(self.launch('--print-config', *command, status=2).stderr, error)
                self.assertFalse(self.profile.exists())
        split = self.settings('--view', 'l,c', '--compare', 'off', '--sim-rate', '2x')
        self.assertEqual(split['c-sim-steps'], '2')

    def test_informational_actions_bypass_config_and_activation(self):
        self.assertIn('Usage:', self.launch('--config', 'missing', '--help').stdout)
        self.assertIn('--hud', self.launch('--help', 'recording').stdout)
        self.assertIn('missing', self.launch('--config', 'missing', status=1).stderr)
        self.assertFalse((self.root / 'data').exists())


if __name__ == '__main__':
    unittest.main()
