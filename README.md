# foo_deezer

### first project to implement Deezer streaming in foobar2000

of course it's vibecoded

> [!CAUTION]
> i will not be responsible for how you use this repo
> https://www.deezer.com/legal/cgu

![deezer flows](./docs/screenshots/foobar2000_neXjvP9tLf.png)
![album search](./docs/screenshots/foobar2000_6X3NpQyixQ.png)

## installation

1. download component from releases (or build by yourself) and install it
1. go to **File > Preferences > Tools > Deezer** and paste your Deezer ARL
   > [!IMPORTANT]
   > this project requires a Deezer account with _Premium or Family subscription_, **free accounts wouldn't be supported**
1. add **Deezer Library** and **Deezer Search** UI elements using layout edit

## build

- Visual Studio 2022 Build Tools
- Windows SDK 10.0.26100.0
- foobar2000 SDK 2026-10-01 in `.cache/sdk`
- nlohmann/json in `.deps/nlohmann`
- SQLite amalgamation in `.deps/sqlite3`

```powershell
.\build.ps1
```
