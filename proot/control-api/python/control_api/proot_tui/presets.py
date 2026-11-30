"""Explicit harness presets.  Nothing here is a PRoot default."""
from __future__ import annotations

import argparse
import os
from dataclasses import dataclass, field

from .. import ProotConfig
from .termux_paths import add_termux_runtime_binds


@dataclass(frozen=True)
class Binding:
    host: str
    guest: str
    mode: str = 'ro'

    def argument(self):
        return f'{self.host}:{self.guest}:{self.mode}'


@dataclass
class HarnessConfig:
    proot_path: str = 'proot'
    termux_paths: bool = False
    rootfs: str | None = None
    binds: list[Binding] = field(default_factory=list)
    rw_dirs: list[str] = field(default_factory=list)
    proxy: str | None = None
    proc_isolated: bool = False
    with_storage: bool = False
    net_policy: str = 'deny'
    shell: str | None = None
    command: tuple[str, ...] = ()
    cwd: str | None = None

    def summary(self):
        return {
            'mode': 'termux-paths' if self.termux_paths else 'rootfs',
            'rootfs': self.rootfs or ('(Termux prefix)' if self.termux_paths else '(required)'),
            'bindings': [b.argument() for b in self.binds],
            'rw_dirs': list(self.rw_dirs),
            'proxy': self.proxy or '(none)',
            'proc_isolated': self.proc_isolated,
            'storage': ('enabled' if self.with_storage else 'masked')
            if self.termux_paths else 'not configured',
            'net_policy': self.net_policy,
        }


def parse_bind(value: str) -> Binding:
    parts = value.split(':')
    if len(parts) not in (2, 3) or not parts[0].startswith('/') or not parts[1].startswith('/'):
        raise ValueError('bind must be HOST:GUEST[:ro|rw|mask]')
    mode = parts[2] if len(parts) == 3 else 'ro'
    if mode not in ('ro', 'rw', 'mask'):
        raise ValueError('bind mode must be ro, rw, or mask')
    return Binding(parts[0], parts[1], mode)


def default_config(**overrides):
    values = dict(overrides)
    termux_paths = values.get('termux_paths') is True
    configured_binds = values.pop('binds', None)
    if values.get('rootfs'):
        termux_paths = False
    values['termux_paths'] = termux_paths

    binds = []
    if termux_paths:
        prefix = os.environ.get('PREFIX', '/data/data/com.termux/files/usr')
        home = os.environ.get('HOME', prefix + '/home')
        binds.extend((Binding(prefix, prefix, 'ro'),
                      Binding(home, home, 'ro')))
        add_termux_runtime_binds(HarnessConfig(termux_paths=True, binds=binds))
    if configured_binds:
        binds.extend(configured_binds)

    cfg = HarnessConfig(termux_paths=termux_paths, binds=binds)
    for key, value in values.items():
        if value is not None:
            setattr(cfg, key, value)
    return cfg


def build_config(config: HarnessConfig) -> ProotConfig:
    """Translate a resolved harness config into generic PRoot arguments."""
    if config.with_storage and not config.termux_paths:
        raise ValueError('--with-storage only applies to the Termux paths preset')
    args = []
    # ``--termux-paths`` is a termux-isolated launcher option, not a PRoot
    # option.  Here the mode is represented by explicit bindings instead.
    if not config.termux_paths and config.rootfs:
        args += ['-r', config.rootfs]
    elif not config.termux_paths:
        raise ValueError('rootfs mode requires --rootfs')
    args += ['--net-policy', config.net_policy, '--net-allow', '*']
    for binding in config.binds:
        args += ['-b', binding.argument()]
    for path in config.rw_dirs:
        args += ['--rw-dir', path]
    if config.termux_paths and not config.with_storage:
        # The storage policy belongs to this explicit Termux harness preset.
        host_home = os.environ.get('HOME', '/data/data/com.termux/files/home')
        storage_home = host_home + '/storage'
        args += ['-b', f'{host_home}/storage:{storage_home}:mask',
                 '-b', '/storage/emulated/0:/storage/emulated/0:mask',
                 '-b', '/storage/self/primary:/storage/self/primary:mask',
                 '-b', '/storage/emulated/0:/sdcard:mask']
    if config.proxy:
        args += ['--proxy', config.proxy]
    if config.proc_isolated:
        args.append('--proc-isolated')
    shell = config.shell or os.environ.get('SHELL') or '/bin/sh'
    guest_command = tuple(config.command or (shell,))
    env = dict(os.environ)
    if config.termux_paths:
        # Keep PRoot infrastructure in the explicitly selected Termux tmpdir.
        termux_tmp = env.get('TMPDIR') or '/data/data/com.termux/files/usr/tmp'
        if not env.get('TMPDIR'):
            env['TMPDIR'] = termux_tmp
        if not env.get('PROOT_TMP_DIR'):
            env['PROOT_TMP_DIR'] = termux_tmp
        if not env.get('PROOT_RUNTIME_DIR'):
            env['PROOT_RUNTIME_DIR'] = termux_tmp
    env['TERM'] = 'xterm-kitty'
    env.setdefault('COLORTERM', 'truecolor')
    return ProotConfig(proot_path=config.proot_path, args=tuple(args),
                       guest_command=guest_command, env=env, cwd=config.cwd)


def argument_parser():
    p = argparse.ArgumentParser(description='Interactive PRCT Textual harness')
    p.add_argument('--proot', dest='proot_path', default='proot')
    p.add_argument('--termux-paths', action='store_true', default=None)
    p.add_argument('--rootfs')
    p.add_argument('--bind', dest='binds', action='append', type=parse_bind)
    p.add_argument('--rw-dir', dest='rw_dirs', action='append', default=[])
    p.add_argument('--proxy')
    p.add_argument('--proc-isolated', action='store_true', default=None)
    p.add_argument('--no-proc-isolated', action='store_false', dest='proc_isolated')
    p.add_argument('--with-storage', action='store_true')
    p.add_argument('--shell')
    p.add_argument('command', nargs=argparse.REMAINDER)
    return p


def config_from_args(argv=None):
    ns = argument_parser().parse_args(argv)
    values = vars(ns)
    command = tuple(values.pop('command'))
    if command and command[0] == '--': command = command[1:]
    values['command'] = command
    if values.get('rootfs'):
        values['termux_paths'] = False
    elif values.get('termux_paths') is None:
        values['termux_paths'] = False
    if values.get('with_storage') and not values.get('termux_paths'):
        raise SystemExit('--with-storage requires --termux-paths')
    return default_config(**values)
