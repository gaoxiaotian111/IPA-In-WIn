"""Entry point for the library, isolated app windows, and packaged checks."""
import argparse
import json
from pathlib import Path
import sys

ROOT = (Path(sys.executable).parent if getattr(sys, "frozen", False)
        else Path(__file__).resolve().parents[1] / "app")


def main():
    parser = argparse.ArgumentParser(description="Windows IPA 工作台")
    parser.add_argument("ipa", nargs="?", type=Path)
    parser.add_argument("--run", type=Path)
    parser.add_argument("--hidden-window", action="store_true", help="隐藏原生播放器窗口")
    parser.add_argument("--exec-timeout-ms", type=int, help="原生客体运行时限（毫秒）")
    parser.add_argument("--trace", action="store_true")
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--self-test-gui", action="store_true")
    parser.add_argument("--self-test-rendering", action="store_true")
    parser.add_argument("--self-test-loader", action="store_true")
    parser.add_argument("--self-test-swift", action="store_true")
    parser.add_argument("--self-test-dispatch", action="store_true")
    parser.add_argument("--self-test-objc", action="store_true")
    parser.add_argument("--self-test-operations", action="store_true")
    parser.add_argument("--self-test-posix", action="store_true")
    parser.add_argument("--self-test-uikit", action="store_true")
    parser.add_argument("--self-test-defaults", action="store_true")
    parser.add_argument("--self-test-cxx", action="store_true")
    parser.add_argument("--self-test-files", action="store_true")
    parser.add_argument("--self-test-stdio", action="store_true")
    parser.add_argument("--self-test-data", action="store_true")
    parser.add_argument("--self-test-abi", action="store_true")
    parser.add_argument("--self-test-sandbox", action="store_true")
    parser.add_argument("--self-test-sandbox-files", action="store_true")
    parser.add_argument("--self-test-locale", action="store_true")
    parser.add_argument("--self-test-tls", action="store_true")
    parser.add_argument("--self-test-vm", action="store_true")
    parser.add_argument("--self-test-stdio-write", action="store_true")
    parser.add_argument("--self-test-atomics", action="store_true")
    parser.add_argument("--self-test-semaphores", action="store_true")
    parser.add_argument("--self-test-diagnostics", action="store_true")
    parser.add_argument("--self-test-signals", action="store_true")
    parser.add_argument("--self-test-foundation-locale", action="store_true")
    parser.add_argument("--self-test-charsets", action="store_true")
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    if any((args.self_test, args.self_test_gui, args.self_test_rendering, args.self_test_loader,
            args.self_test_swift, args.self_test_dispatch, args.self_test_objc,
            args.self_test_operations, args.self_test_posix, args.self_test_uikit,
            args.self_test_defaults, args.self_test_cxx, args.self_test_files,
            args.self_test_stdio, args.self_test_data, args.self_test_abi,
            args.self_test_sandbox, args.self_test_sandbox_files, args.self_test_locale, args.self_test_tls,
            args.self_test_vm, args.self_test_stdio_write, args.self_test_atomics,
            args.self_test_semaphores, args.self_test_diagnostics, args.self_test_signals,
            args.self_test_foundation_locale, args.self_test_charsets)):
        if args.self_test_charsets:
            from verify_charsets import run_checks
        elif args.self_test_foundation_locale:
            from verify_foundation_locale import run_checks
        elif args.self_test_signals:
            from verify_signals import run_checks
        elif args.self_test_diagnostics:
            from verify_diagnostics import run_checks
        elif args.self_test_semaphores:
            from verify_semaphores import run_checks
        elif args.self_test_atomics:
            from verify_atomics import run_checks
        elif args.self_test_stdio_write:
            from verify_stdio_write import run_checks
        elif args.self_test_vm:
            from verify_vm import run_checks
        elif args.self_test_tls:
            from verify_tls import run_checks
        elif args.self_test_locale:
            from verify_locale import run_checks
        elif args.self_test_sandbox_files:
            from verify_sandbox_files import run_checks
        elif args.self_test_sandbox:
            from verify_sandbox import run_checks
        elif args.self_test_abi:
            from verify_abi import run_checks
        elif args.self_test_stdio:
            from verify_stdio import run_checks
        elif args.self_test_data:
            from verify_data import run_checks
        elif args.self_test_files:
            from verify_files import run_checks
        elif args.self_test_defaults:
            from verify_defaults import run_checks
        elif args.self_test_cxx:
            from verify_cxx import run_checks
        elif args.self_test_uikit:
            from verify_uikit import run_checks
        elif args.self_test_operations:
            from verify_operations import run_checks
        elif args.self_test_posix:
            from verify_posix import run_checks
        elif args.self_test_objc:
            from verify_objc import run_checks
        elif args.self_test_dispatch:
            from verify_dispatch import run_checks
        elif args.self_test_loader:
            from verify_loader import run_checks
        elif args.self_test_swift:
            from verify_swift import run_checks
        elif args.self_test_rendering:
            from verify_rendering import run_checks
        elif args.self_test_gui:
            from verify_gui import run_checks
        else:
            from verify_runtime import run_checks
        result = run_checks(ROOT / "apps")
        text = json.dumps(result, ensure_ascii=False, indent=2)
        if args.output:
            args.output.parent.mkdir(parents=True, exist_ok=True)
            args.output.write_text(text, encoding="utf-8")
        elif sys.stdout:
            print(text)
        return

    from PySide6.QtWidgets import QApplication
    app = QApplication([sys.argv[0]])
    app.setApplicationName("IPA 工作台")
    path = args.run or args.ipa
    if path:
        from runtime.package import unity_app_info
        from zipfile import BadZipFile
        try:
            info = unity_app_info(path) if path.is_file() and path.suffix.lower() == ".ipa" else None
        except (OSError, BadZipFile, ValueError):
            info = None
        if info:
            from native_player import play
            try:
                code, report = play(path, ROOT, info, hidden=args.hidden_window, timeout_ms=args.exec_timeout_ms)
                if code in (0, 124) or args.hidden_window:
                    sys.exit(code)
                message = f"原生播放器已停止。运行记录保存在 {report.with_suffix('.log')}"
            except (OSError, ValueError) as exc:
                code, message = 1, str(exc)
            if args.hidden_window:
                if sys.stderr: print(message, file=sys.stderr)
            else:
                from PySide6.QtWidgets import QMessageBox
                QMessageBox.warning(None, "原生播放器", message)
            sys.exit(code)
        from player import PlayerWindow
        window = PlayerWindow(path.resolve(), ROOT, trace=args.trace)
    else:
        from library import LibraryWindow
        window = LibraryWindow(ROOT, trace=args.trace)
    window.show()
    sys.exit(app.exec())


if __name__ == "__main__":
    main()
