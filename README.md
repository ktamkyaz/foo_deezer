# foo_deezer

### first project to implement Deezer streaming in foobar2000

of course it's vibecoded

> [!CAUTION]
> i will not be responsible for how you use this repo
> https://www.deezer.com/legal/cgu

![deezer flows](./docs/screenshots/1.png)
![album search](./docs/screenshots/2.png)

## installation

1. download component from releases (or build by yourself) and install it
1. go to **File > Preferences > Tools > Deezer** and paste your Deezer ARL
> [!IMPORTANT]
> this project requires a Deezer account with _Premium or Family subscription_, **free accounts wouldn't be supported**
3. add **Deezer Library** and **Deezer Search** UI elements using layout edit

https://github.com/user-attachments/assets/2e6a33d8-a424-4ad8-9d0f-bf9a5f6fb743

## build

- Visual Studio 2022 Build Tools
- Windows SDK 10.0.26100.0
- foobar2000 SDK 2026-10-01 in `.cache/sdk`
- nlohmann/json in `.deps/nlohmann`
- SQLite amalgamation in `.deps/sqlite3`

```powershell
.\build.ps1
```
