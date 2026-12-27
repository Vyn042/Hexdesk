# hexdesk

Simple remote desktop for Windows, written in C++. No account, no server to install, no external library.

## Use

1. Open hexdesk on both PCs.
2. Click your code to copy it, and send it to the other person.
3. They paste it and click **Connect**.
4. Check that you both see the same 4 digits, then click **Accept**.

Accepting gives full control of the PC: only accept someone you trust.

## Features

- Screen, mouse, keyboard and sound
- Copy and paste text and files both ways
- Two pointers, each with a name
- Several screens
- Reconnects by itself after a network cut
- Direct, encrypted connection between the two PCs

## Build

With Visual Studio 2022 (Desktop development with C++):

```
build.bat
```

The program is created in `build\hexdesk.exe`.

There is also a Linux version (`sh build.sh`), but it has never been compiled or tested yet.

## License

[MIT](LICENSE). The fonts are under the SIL Open Font License (`assets/fonts/LICENSES`).
