# MinimalAlarm

Windows x64 便携闹钟，主窗口显示当前日期、星期和时间。

## 下载

打开 [GitHub Releases](https://github.com/1bit-monster7/MinimalAlarm/releases/latest)，下载 [MinimalAlarm-Windows-x64.zip](https://github.com/1bit-monster7/MinimalAlarm/releases/latest/download/MinimalAlarm-Windows-x64.zip)。解压到一个固定文件夹，再双击 `MinimalAlarm.exe`。

## 功能

- **日期和时间**：可选今天或未来的日期。只选日期时，到那天就提醒，也可以指定时、分、秒。关机错过的闹钟会在下次启动软件时补提醒。
- **多闹钟和备注**：每条闹钟可独立编辑、删除和添加备注。响铃时会显示对应备注，直到手动停止。同一时间到点的闹钟会依次提醒。
- **历史记录**：停止提醒后会记录设定时间、备注和停止时间，支持逐条删除和确认后清空历史。
- **托盘和界面尺寸**：支持登录 Windows 后自动启动、关闭窗口后继续在托盘运行，以及小、中、大三档界面尺寸。

## 怎么用

1. 首次打开时，按需勾选「登录 Windows 后自动启动」。
2. 点主窗口的「管理 → 新增」。若要修改下一条闹钟，也可以直接点主窗口的日期栏。
3. 在日历里选日期。需要定在某一刻时，打开「指定时间」，输入时、分、秒。鼠标停在任一时间格上滚动滚轮，可以循环增减这一格。
4. 按需填入备注，例如「缴纳停车费」，然后点「保存闹钟」。响铃后，点「停止提醒」结束本次提醒。
5. 在「管理 → 历史」查看已停止的提醒。要调窗口大小，点主窗口的「尺寸」。要重新打开或退出程序，可右键系统托盘里的闹钟图标。

## 界面截图

以下截图来自实际运行的软件，使用示例闹钟。

| 主窗口 | 响铃提醒 |
| :---: | :---: |
| ![主窗口显示当前时间和下一条提醒](screenshots/main.png) | ![响铃窗口显示备注与停止提醒按钮](screenshots/ringing.png) |

| 设置日期、时间和备注 | 闹钟历史 |
| :---: | :---: |
| ![日期选择器中的时分秒输入与备注](screenshots/date-picker.png) | ![闹钟历史页面中的时间、备注和删除按钮](screenshots/history.png) |

## 从源码打包

安装 Visual Studio 的 C++ 桌面开发工具和 CMake，然后双击 `package-windows.bat`。脚本会编译 Windows x64 版，并在桌面生成 `MinimalAlarm-Windows-x64.zip`。
