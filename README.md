# LiteWall

A tiny animated desktop wallpaper for Windows 10/11, written in native C++ with
Win32 + Direct3D 11. One ~300 KB `.exe`, no installer, no runtime dependencies.

> Work in progress. Full documentation is added as features land.

## Build

```bat
cmake -S . -B build -A x64
cmake --build build --config Release
```

Output: `build\Release\LiteWall.exe`.

## License

MIT, see [LICENSE](LICENSE).
