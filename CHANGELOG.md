# Changelog

## Unreleased

- **Renamed LiteWall to Mesa.** The executable is now `Mesa.exe`, settings live
  in `%APPDATA%\Mesa`, and "Start with Windows" uses the `Mesa` value under
  `HKCU\Software\Microsoft\Windows\CurrentVersion\Run`.
  - Automatic settings migration: on first start, if `%APPDATA%\LiteWall`
    exists and `%APPDATA%\Mesa` does not, the folder (settings, recent
    wallpapers, thumbnails) is moved over. If the old `LiteWall` startup entry
    exists, it is removed and a `Mesa` entry for the new executable is created,
    so "Start with Windows" keeps its setting. Nothing to do by hand.
  - Delete your old `LiteWall.exe` after starting `Mesa.exe` once. If the old
    app is still running, exit it from its tray icon first.
- Tray flyout panel replaces the right-click menu (left-click the tray icon;
  right-click shows Open / Exit).

## Earlier versions

See the GitHub Releases page for 1.0.x (released as LiteWall).
