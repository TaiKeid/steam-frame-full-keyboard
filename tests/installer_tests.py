#!/usr/bin/env python3
"""Exercise the real installer with a host binary and an isolated install root."""
import os
import fcntl
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

source = Path(sys.argv[1]).resolve()
binary = Path(sys.argv[2]).resolve()

with tempfile.TemporaryDirectory(prefix="full-keyboard-installer-") as directory:
    root = Path(directory)
    package = root / "package"
    (package / "bin").mkdir(parents=True)
    shutil.copy2(source / "scripts/install-local.sh", package / "install.sh")
    for kind in ("layouts", "languages", "themes"):
        shutil.copytree(source / kind, package / "share/framekeyboard" / kind)
    shutil.copy2(source / "design/framekeyboard.png", package / "share/framekeyboard")
    (package / "share/framekeyboard/update").mkdir()
    shutil.copy2(source / "update/update_helper.py",
                 package / "share/framekeyboard/update/update_helper.py")
    # Keep --check and setup real. Stub the version, platform and VR launch.
    wrapper = package / "bin/framekeyboard"
    wrapper.write_text('''#!/bin/sh
if [ "$1" = --version ]; then
    echo "framekeyboard $(cat "$(dirname "$0")/version")"
elif [ "$1" = --data-dir ]; then
    # The service has the instance lock. Record the normal second launch
    # without opening VR or enabling an input backend.
    printf '%s\\n' "$@" > "$HOME/shown"
else
    # Only the test binary and its fake manager share this private lock.
    export FRAMEKEYBOARD_INSTALL_RUNTIME_DIR="${FRAMEKEYBOARD_INSTALL_RUNTIME_DIR:-$XDG_RUNTIME_DIR/framekeyboard}"
    exec "$TEST_BINARY" "$@"
fi
''')
    wrapper.chmod(0o755)
    version = package / "bin/version"
    version.write_text("9.0.1")
    commands = root / "commands"
    commands.mkdir()
    (commands / "uname").write_text('#!/bin/sh\necho aarch64\n')
    # Exercise the script's XDG fallback without opening the login session's lock.
    (commands / "id").write_text('#!/bin/sh\n[ "$1" = -u ] && echo 4294967295\n')
    # Stand in for the user service manager. Hold the real test lock until
    # the launcher asks the hidden instance to show, just as on the Frame.
    (commands / "systemctl").write_text('''#!/usr/bin/env python3
import fcntl, os, subprocess, sys
from pathlib import Path
home = Path.home()
with (home / "manager").open("a") as log:
    print(*sys.argv[1:], file=log)
if sys.argv[1:] == ["--user", "daemon-reload"]:
    drop_in = home / ".config/systemd/user/steam.service.d/50-framekeyboard-stream.conf"
    if os.environ.get("FAIL_STREAM_SAVE") and drop_in.exists():
        # Block the final config rename even as root, keeping the original
        # file available for inspection and the service directory writable.
        config = home / ".config/framekeyboard/config.json"
        config.rename(home / "saved-before-streaming")
        config.mkdir()
    sys.exit(0)
assert sys.argv[1:] == ["--user", "start", "framekeyboard-autostart.service"]
with (Path(os.environ["FRAMEKEYBOARD_INSTALL_RUNTIME_DIR"]) / "vr.lock").open("a") as lock:
    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    subprocess.Popen(["sh", "-c", 'for i in $(seq 1 100); do test -e "$HOME/shown" && break; sleep .05; done'],
                     pass_fds=(lock.fileno(),), stdin=subprocess.DEVNULL,
                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
''')
    (commands / "busctl").write_text('#!/bin/sh\nexit 1\n')
    real_mv = shutil.which("mv")
    real_cp = shutil.which("cp")
    (commands / "cp").write_text('''#!/bin/sh
"$REAL_CP" "$@" || exit $?
if [ "${ASSERT_INSTANCE_LOCK:-}" = 1 ]; then
    python3 "$LOCK_CHECK" || exit $?
fi
[ "${FAIL_COPY:-}" != 1 ]
''')
    (commands / "check-lock.py").write_text('''import fcntl,os
from pathlib import Path
lock=(Path(os.environ['FRAMEKEYBOARD_INSTALL_RUNTIME_DIR'])/'vr.lock').open('a')
try:
    fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB)
except BlockingIOError:
    raise SystemExit(0)
raise SystemExit('installer did not hold instance exclusion during copy')
''')
    (commands / "mv").write_text('''#!/bin/sh
for last do :; done
fixture_current="$(realpath -m -- "${FRAMEKEYBOARD_INSTALL_HOME:-$HOME}/.local/share/framekeyboard")/current"
if [ "${FAIL_ACTIVATION:-}" = 1 ] && [ "$last" = "$fixture_current" ]; then
    exit 1
fi
"$REAL_MV" "$@" || exit $?
if [ "${STOP_AFTER_SWITCH:-}" = 1 ] && [ "$last" = "$fixture_current" ]; then
    kill -TERM "$PPID"
fi
''')
    for path in commands.iterdir():
        path.chmod(0o755)
    install_home = root / "install"
    config = install_home / ".config/framekeyboard/config.json"
    config.parent.mkdir(parents=True)
    config.write_text('user configuration must remain untouched')
    runtime = root / "runtime"
    runtime.mkdir(mode=0o700)
    base_env = dict(
        os.environ,
        XDG_RUNTIME_DIR=str(runtime),
        TEST_BINARY=str(binary),
        REAL_MV=real_mv,
        REAL_CP=real_cp,
        LOCK_CHECK=str(commands / "check-lock.py"),
        PATH=f"{commands}:{os.environ['PATH']}",
    )
    for key in ("FRAMEKEYBOARD_INSTALL_HOME", "FRAMEKEYBOARD_INSTALL_RUNTIME_DIR",
                "FRAMEKEYBOARD_INSTALL_STREAM_RUNTIME"):
        base_env.pop(key, None)
    env = dict(base_env, FRAMEKEYBOARD_INSTALL_HOME=str(install_home),
               FRAMEKEYBOARD_INSTALL_RUNTIME_DIR=str(runtime))
    releases = install_home / ".local/share/framekeyboard/releases"
    current = releases.parent / "current"

    def fresh(name, *args, script=package / "install.sh", streaming=True, fail_save=False):
        home = root / name
        home.mkdir()
        private = root / ("runtime-" + name.replace(" ", "-"))
        private.mkdir(mode=0o700)
        if streaming:
            steam = home / ".local/share/Steam/steamrtarm64/libopenvr_api.so"
            steam.parent.mkdir(parents=True)
            steam.touch()
        isolated = dict(base_env, HOME=str(home), XDG_CONFIG_HOME=str(home / ".config"),
                        XDG_RUNTIME_DIR=str(private))
        if fail_save:
            isolated["FAIL_STREAM_SAVE"] = "1"
            units = home / ".config/systemd/user/steam.service.d"
            units.mkdir(parents=True)
            (units / "other.conf").write_text("keep")
        result = subprocess.run(["bash", str(script), *args], env=isolated,
                                capture_output=True, text=True, timeout=35)
        if fail_save:
            assert result.returncode == 1 and "setup did not finish" in result.stderr
            return home, isolated
        assert result.returncode == 0, result.stdout + result.stderr
        if not streaming:
            assert "Streaming support couldn't be set up" in result.stderr, result.stderr
        return home, isolated

    lib = package / "lib/framekeyboard"
    lib.mkdir(parents=True)
    (lib / "framekeyboard-stream.so").touch()
    gate = lib / "framekeyboard-stream-gate"
    gate.write_text("#!/bin/sh\nexit 0\n")
    gate.chmod(0o755)
    # Redirected validation roots cannot redirect systemctl's user manager.
    # Even a completely fresh target must leave setup to a separate test.
    for mode in ("home", "runtime", "both", "stream"):
        login = root / ("login-" + mode)
        target = root / ("staged-" + mode) if mode in ("home", "both") else login
        session = root / ("session-" + mode)
        session.mkdir(mode=0o700)
        login.mkdir()
        isolated = dict(base_env, HOME=str(login), XDG_CONFIG_HOME=str(login / ".config"),
                        XDG_RUNTIME_DIR=str(session))
        if mode in ("runtime", "both"):
            isolated["FRAMEKEYBOARD_INSTALL_RUNTIME_DIR"] = str(session / "private")
        if mode == "stream":
            isolated["FRAMEKEYBOARD_INSTALL_STREAM_RUNTIME"] = str(session / "stream")
        if target != login:
            isolated["FRAMEKEYBOARD_INSTALL_HOME"] = str(target)
        subprocess.run(["bash", str(package / "install.sh")], env=isolated, check=True,
                       capture_output=True, timeout=10)
        assert (target / ".local/share/framekeyboard/current/bin/framekeyboard").is_file()
        for directory in {target, login}:
            assert not any((directory / item).exists() for item in (".config", "manager", "shown")), mode

    for streaming in (True, False):
        home, isolated = fresh(f"defaults {streaming}", streaming=streaming)
        saved = home / ".config/framekeyboard/config.json"
        settings = json.loads(saved.read_text())
        for key in ("replace_native_keyboard", "start_with_steamos", "swipe_typing",
                    "typing_suggestions", "key_flicks", "curved_keyboard"):
            assert settings[key] is True, key
        assert settings["hide_numpad"] is False and settings["shortcuts"] is False
        assert settings["streaming_support"] is streaming
        units = home / ".config/systemd/user"
        service = "framekeyboard-autostart.service"
        assert (units / "steamvr.service.wants" / service).resolve(strict=True) == units / service
        assert (units / "steam.service.d/50-framekeyboard-stream.conf").is_file() is streaming
        assert (home / "manager").read_text().splitlines().count("--user start " + service) == 1
        assert (home / "shown").read_text().splitlines()[2:] == ["--vr", "--input", "ei", "--start-enabled"]
        # Keep a user's changes and don't launch a second time on reinstall.
        settings["key_flicks"] = False
        saved.write_text(json.dumps(settings))
        (home / "shown").unlink()
        calls = (home / "manager").read_bytes()
        subprocess.run(["bash", str(package / "install.sh")], env=isolated, check=True,
                       capture_output=True, timeout=10)
        assert saved.read_text() == json.dumps(settings)
        assert not (home / "shown").exists() and (home / "manager").read_bytes() == calls

    failed, _ = fresh("failed save", fail_save=True)
    drop_ins = failed / ".config/systemd/user/steam.service.d"
    assert not json.loads((failed / "saved-before-streaming").read_text())["streaming_support"]
    assert not (drop_ins / "50-framekeyboard-stream.conf").exists(), "unsaved streaming setup survived"
    assert (drop_ins / "other.conf").read_text() == "keep"
    # Reload for startup, provisional streaming setup and its rollback.
    assert (failed / "manager").read_text().splitlines() == ["--user daemon-reload"] * 3
    assert not (failed / "shown").exists()

    wizard = root / "framekeyboard-installer.ABC123" / package.name
    shutil.copytree(package, wizard)
    for name, args, script in [
            ("opt-out", ["--no-defaults"], package / "install.sh"),
            ("older wizard", [], wizard / "install.sh"),
            ("alternate", ["--no-defaults", str(package)], package / "install.sh"),
            ("trailing flag", [str(package), "--no-defaults"], package / "install.sh")]:
        home, isolated = fresh(name, *args, script=script)
        assert (home / ".local/share/framekeyboard/current/bin/framekeyboard").exists()
        assert not any((home / item).exists() for item in [".config", "manager", "shown"])
        # Reinstalling without a config must not opt an existing installation in.
        subprocess.run(["bash", str(package / "install.sh")], env=isolated, check=True,
                       capture_output=True, timeout=10)
        assert not any((home / item).exists() for item in [".config", "manager", "shown"])

    for args in [["--bad-option"], [str(package), str(package)]]:
        result = subprocess.run(["bash", str(package / "install.sh"), *args], env=env,
                                capture_output=True, text=True)
        assert result.returncode and "--no-defaults" in result.stderr and not current.exists()

    # A user who uninstalled but kept settings may use a separate XDG directory.
    kept = root / "kept"
    xdg = kept / "settings/framekeyboard/config.json"
    xdg.parent.mkdir(parents=True)
    xdg.write_text('{"schema_version":1}')
    kept_runtime = kept / "runtime"
    kept_runtime.mkdir(mode=0o700)
    kept_env = dict(base_env, HOME=str(kept), XDG_CONFIG_HOME=str(xdg.parent.parent),
                    XDG_RUNTIME_DIR=str(kept_runtime))
    subprocess.run(["bash", str(package / "install.sh")], env=kept_env, check=True,
                   capture_output=True, timeout=10)
    assert xdg.read_text() == '{"schema_version":1}' and not (kept / "manager").exists()

    def install(success, package_override=None, **extra):
        arguments = ["bash", str(package / "install.sh")]
        if package_override:
            arguments.append(str(package_override))
        result = subprocess.run(
            arguments,
            env=dict(env, **extra), capture_output=True, text=True,
        )
        assert (result.returncode == 0) == success, result.stdout + result.stderr
        assert config.read_text() == 'user configuration must remain untouched'
        assert not list(releases.glob(".install-*")), "failed install left staging directory"
        assert not list(releases.parent.glob(".links.*")), "temporary links leaked"
        return result

    theme = package / "share/framekeyboard/themes/graphite.json"
    good_theme = theme.read_bytes()
    theme.write_text('{broken')
    install(False)
    assert not (releases / "9.0.1").exists() and not current.exists()
    theme.write_bytes(good_theme)
    install(True)
    first = current.resolve()
    desktop = install_home / ".local/share/applications/framekeyboard.desktop"
    icon = current / "share/framekeyboard/framekeyboard.png"
    assert icon.is_file() and f"Icon={icon}\n" in desktop.read_text()
    assert first.name.startswith("9.0.1-install-")
    assert (first / ".full-keyboard-production.json").is_file()
    install(True)  # Reinstallation stages a fresh copy of the same version.
    second = current.resolve()
    assert second != first and not first.exists()
    assert (second / "bin/version").read_text() == "9.0.1"
    dev = releases / "dev-unmarked"
    dev.mkdir()
    (dev / "source").write_text("manual deployment")
    moved = releases / "dev-copy"
    moved.mkdir()
    shutil.copy2(second / ".full-keyboard-production.json", moved / ".full-keyboard-production.json")
    (moved / "source").write_text("copied development deployment")
    previous = releases.parent / "previous"
    previous.symlink_to(os.readlink(current))
    version.write_text("9.0.2")
    theme.write_text('{broken')
    install(False)
    assert current.resolve() == second and not list(releases.glob("9.0.2-*"))
    theme.write_bytes(good_theme)
    install(False, FAIL_COPY="1")
    assert current.resolve() == second and not list(releases.glob("9.0.2-*"))
    install(False, FAIL_ACTIVATION="1")
    assert current.resolve() == second and not list(releases.glob("9.0.2-*"))
    install(True, ASSERT_INSTANCE_LOCK="1")
    third = current.resolve()
    assert third.name.startswith("9.0.2-install-") and not second.exists()
    assert not previous.is_symlink(), "known deleted production previous link was retained"
    assert (dev / "source").read_text() == "manual deployment"
    assert (moved / "source").read_text() == "copied development deployment"
    previous.symlink_to("releases/dev-unmarked")
    # Use the modern installer for an older package, rather than its legacy script/helper.
    legacy = root / "legacy"
    shutil.copytree(package, legacy)
    (legacy / "share/framekeyboard/framekeyboard.png").unlink()
    (legacy / "bin/version").write_text("9.0.0")
    (legacy / "share/framekeyboard/update/update_helper.py").write_text("raise SystemExit(1)\n")
    install(True, package_override=legacy)
    fourth = current.resolve()
    assert "Icon=input-keyboard\n" in desktop.read_text()
    assert fourth.name.startswith("9.0.0-install-") and not third.exists()
    assert os.readlink(previous) == "releases/dev-unmarked", "unmarked previous link was changed"
    # Acquire the real instance-lock inode in this fixture, never the desktop's lock.
    before = {str(p.relative_to(install_home)): p.read_bytes() for p in install_home.rglob("*")
              if p.is_file() and not p.is_symlink()}
    with (runtime / "vr.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        result = install(False)
        assert "Full Keyboard is running" in result.stderr
    after = {str(p.relative_to(install_home)): p.read_bytes() for p in install_home.rglob("*")
             if p.is_file() and not p.is_symlink()}
    assert before == after and current.resolve() == fourth, "running-instance refusal changed files"
    version.write_text("9.0.3")
    alias = root / "home-alias"
    alias.symlink_to(install_home)
    install(False, STOP_AFTER_SWITCH="1", FRAMEKEYBOARD_INSTALL_HOME=str(alias))
    assert current.exists() and (current / "bin/version").read_text() == "9.0.3", \
        "interrupted activation removed the release now named by current"
    assert fourth.exists(), "interrupted install removed the old recovery release"
    assert "Name=Full Keyboard" in (install_home / ".local/share/applications/framekeyboard.desktop").read_text()
    print("Validation, production replacement/reinstall/downgrade, dev preservation, instance exclusion and interruption passed.")
