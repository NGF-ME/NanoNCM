# NanoNCM

**在第七代 iPod nano 上听网易云音乐。**

[![License: Apache-2.0](https://img.shields.io/badge/License-Apache_2.0-blue.svg)](LICENSE)

> ⚠️ **仅供学习研究使用。**
> 本项目只用于研究嵌入式系统、蓝牙网络和音频解码等技术，请勿用于任何商业用途。
> 本项目与网易云音乐（网易公司）、Apple 均无任何关联，也未获得其授权或认可。
>
> - **内容版权与服务条款。** 项目调用的是网易云音乐非公开的客户端接口，音乐内容的版权归各权利人所有。请遵守网易云音乐的服务条款，只播放和缓存你有权收听的内容，不要传播缓存或下载的音频文件。
> - **账号风险。** 使用第三方客户端可能违反服务条款，并导致账号受限。由此产生的一切后果由使用者自行承担。
> - **侵权处理。** 如有权利人认为本项目侵犯其权益，请联系我们，我们会尽快处理。

NanoNCM 是运行在 [NanoApps](https://github.com/nfzerox/NanoApps) 上的网易云音乐客户端，由两部分组成：

- 常驻后台的 **NanoNCM 服务**，负责网易云 API、播放、缓存和下载；
- 一个触屏 **NetEase app**。

联网全部交给 [NanoNET](https://github.com/NGF-ME/NanoNET)（蓝牙 PAN 网络服务）：iPod 通过手机的蓝牙网络共享上网。

## 功能

- **扫码登录。** 用手机上的网易云音乐 App 扫描 iPod 上显示的二维码即可登录。登录凭据只保存在 iPod 上。
- **浏览和搜索。** 可以浏览我的歌单、歌单详情，也可以搜索歌曲。
- **在线播放。**
  - 支持 MP3 和 FLAC，音质可选标准 128k、较高 192k、极高 320k、无损 FLAC 和 Hi-Res（高采样率按整数倍降到 44.1/48 kHz 输出）。
  - 播放器在后台服务里运行，退出 app 或锁屏后继续播放（播放时阻止系统休眠，暂停后恢复正常休眠）。
  - 支持上一首/下一首、拖动进度，以及列表循环和单曲循环。
- **耳机线控和机身按键。** 播放/暂停键单击是暂停或继续，双击下一首，三击上一首。
- **缓存与下载。**
  - 听过的歌会自动缓存，缓存上限可以设置。
  - 可以把整首歌下载保存在本地，离线也能播放。下载文件会写入标题、歌手、专辑等标签（MP3 用 ID3v2.4，FLAC 用 Vorbis Comment）。
  - 下载管理页显示进度，可以对单首或全部下载暂停、继续、取消，失败的可以重试。
  - 下载的歌可以加入 iPod 自带的“音乐”：在 iPod 上一键同步（需要 [NanoSYNC](https://github.com/NGF-ME/NanoSYNC) 的 Music Sync app），或在 Mac 上用 `tools/ipod_import.py` 导入。
- **中文显示。** 自带 16 像素中文字体（Droid Sans Fallback，覆盖 GB2312 和常用繁体字）。

## 运行要求

- 第七代 iPod nano，固件 **1.1.2**（39A10023），并已安装 NanoApps。本版本按 NanoApps 提交 `5fbc622`（运行时 ABI 2）构建。
- iPod 的 **设置里要打开蓝牙**。
- 一台能开蓝牙网络共享（PAN/NAP）的手机。已在 Android（Sony Xperia 1 V）上测试通过。
- 一个网易云音乐账号，以及装有网易云音乐 App 的手机（用来扫码）。能播放哪些歌曲、能选哪些音质，取决于账号权益。

### 依赖的 App（可选）

| App | 仓库 | 用途 |
|---|---|---|
| **Music Sync** | [NGF-ME/NanoSYNC](https://github.com/NGF-ME/NanoSYNC) | 在 iPod 上把 NetEase 下载的歌加入 iPod 自带的“音乐”。NetEase“下载管理”页的 **加入 iPod“音乐”** 按钮会打开它并自动同步。 |

- 只在需要“在 iPod 上把下载加入‘音乐’”时安装。不装也不影响 NetEase 的播放和下载；没装时点这个按钮会提示改用 Mac 工具。
- 需要支持网易云下载的 NanoSYNC 版本（能在它的队列里看到“网易云下载/”）。安装方法见 NanoSYNC 的说明。
- Music Sync 同样只支持固件 1.1.2，iPod 语言要设为 English（NanoApps 的要求）。

## 安装

1. 从 [Releases](../../releases/latest) 页面下载 `NanoNCM-<版本>.zip` 并解压。
2. 把其中的 `Library` 和 `Apps` 文件夹复制到 iPod 磁盘的根目录，与已有的同名文件夹合并。

   安装包里已经带有 NanoNCM 依赖的 NanoNET 服务和 **BT PAN** 设置 app，无需另外安装。
3. 推出 iPod，**重启 iPod**。重启后，新版本的后台服务才会生效。

安装后主屏幕上会出现 **NetEase** 和 **BT PAN**。

## 使用

1. **第一次连接手机：** 在手机上打开蓝牙网络共享，然后在 iPod 上打开 **BT PAN**，点 **Scan**，选中手机并在手机上确认配对。显示 **Online** 即连接成功。
2. **打开 NetEase：** 之后每次打开 NetEase，它都会自动重连上次配对的手机，首页会显示连接状态。
3. **登录：** 点“扫码登录”，用手机上的网易云音乐 App 扫码并确认。
4. **播放：** 在“我的歌单”或“搜索”里选歌播放。在“正在播放”页可以切换循环模式、下载当前歌曲；在“下载管理”页可以管理下载。

## 把下载的歌加入 iPod 的“音乐”

在 NetEase 里“下载到本地”的歌只有 NetEase 自己能播放。要在系统的“音乐”里播放，需要把它们加进 iPod 自带的音乐资料库。这一步不会自动进行，有两种做法：

- **在 iPod 上：** iPod 上装了 Music Sync（[NanoSYNC](https://github.com/NGF-ME/NanoSYNC)，见“依赖的 App”）时，NetEase 的“下载管理”页会显示 **加入 iPod“音乐”（N 首）**。点它，确认后按 Home 键，Music Sync 会自动打开并开始同步，完成后按提示重启 iPod。FLAC 格式的歌无法在 iPod 上转换，需要用下面的 Mac 工具导入。
- **在 Mac 上：** 用 `tools/ipod_import.py`，见下文。电脑上的音频文件也可以这样导入。

两种做法都把已导入的歌记在 `/Data/NetEase/ipod_library.txt`，不会重复导入。

### 用 Mac 导入

```bash
# 需要：Python 3、Xcode 命令行工具（cc）、ffmpeg（brew install ffmpeg）
python3 tools/ipod_import.py --selftest              # 检查签名算法（100 组官方测试向量）
python3 tools/ipod_import.py --netease --dry-run     # 只演练，不写入 iPod
python3 tools/ipod_import.py --netease               # 导入 NetEase 下载的歌
python3 tools/ipod_import.py ~/Music/a.flac b.mp3    # 导入电脑上的文件
```

- **使用前：** 先**重启 iPod**，再连接电脑，让它以磁盘模式挂载。导入完成后推出 iPod，**再重启一次**（见“已知问题”里的“磁盘模式后卡死”）。
- **签名：** 曲库带有用设备 GUID 计算的签名（HashAB）。工具从 USB 序列号读出 GUID，写入前会先校验现有签名，对不上就拒绝写入。
- **备份：** 每次写入前，曲库数据库会备份到 `~/NanoNCM-backups/ipod/<时间>/`，可以用 `--backup-dir` 改位置。
- **自动还原：** 修改先在临时副本上完成，自检（曲目数、SQLite 完整性、两处签名）通过后才写回；中途出错会自动用备份还原。
- **格式：** MP3、AAC 原样复制。FLAC 等 iPod 不支持的格式会转成 Apple Lossless，加 `--aac` 则转成 AAC 256k。
- **空曲库：** 被清空、没有任何歌曲的曲库也能导入。
- **跳过重复：** 资料库里已有同名同歌手的歌会跳过。已导入的 NetEase 歌曲记在 `/Data/NetEase/ipod_library.txt`，下次不会重复导入。

## iPod 上的文件

| 路径 | 内容 |
|---|---|
| `/Library/NanoNCM/nanoncm.hbapp` | NanoNCM 服务 |
| `/Library/NanoNCM/cjk16.bin` | 中文字体 |
| `/Library/NanoNet/nanonet.hbapp` | NanoNET 服务 |
| `/Data/NetEase/cookie.txt` | **登录凭据**（含 `MUSIC_U`）和随机生成的设备 ID。不要分享这个文件；换设备或删除后需重新扫码 |
| `/Data/NetEase/cache/` | 歌曲缓存和下载的歌曲（`<歌曲ID>.mp3/.flac`，以及同名 `.txt` 元数据和 `index.txt`） |
| `/Data/NetEase/cache.cfg` | 缓存上限 |
| `/Data/NetEase/service.loc` | 正在运行的服务地址（自动生成） |
| `/Data/NetEase/ipod_library.txt` | 已导入“音乐”的歌（歌曲 ID、资料库 ID、文件位置），由 Music Sync 和 `ipod_import.py` 写入 |
| `/Data/NetEase/musicsync.request` | “加入 iPod‘音乐’”按钮留给 Music Sync 的一次性同步请求（Music Sync 打开时删除） |
| `/Data/NanoNet/bt.tlv` | 蓝牙配对记录（NanoNET） |

退出登录：在 app 首页退出即可，也可以直接删除 `cookie.txt`。

## 从源码构建

NanoNCM 依赖同级目录里的 [NanoNET](https://github.com/NGF-ME/NanoNET)：它的服务、构建规则和精简 libc 都在 NanoNET 中。先把两个仓库克隆到同一个目录下：

```sh
git clone https://github.com/NGF-ME/NanoNET.git
git clone https://github.com/NGF-ME/NanoNCM.git
```

```
<任意目录>/
├── NanoNET/
└── NanoNCM/
```

准备工作（只需一次）：

```sh
# 1. 工具链：arm-none-eabi-gcc（macOS: brew install arm-none-eabi-gcc），Python 3，git
# 2. 按固定版本拉取第三方源码到 NanoNET/third_party，并自动打上 btstack 补丁
python3 NanoNET/tools/fetch_deps.py NanoNET/deps.txt NanoNCM/deps.txt
# 3. 初始化 NanoApps：创建 Python 环境（含 Pillow、pyelftools），并拉取固定版本的 LVGL
python3 NanoNET/third_party/NanoApps/start setup
```

构建：

```sh
cd NanoNCM
make          # NanoNCM 服务 + NetEase app + 中文字体
make dist     # 同时构建 NanoNET，并在 packages/ 下生成完整安装包和 zip
```

- 如果第三方源码放在别处，可以用 `TP=/path/to/third_party` 指定；NanoNET 不在同级目录时用 `NANONET=/path/to/NanoNET` 指定。
- 构建产物不含本机路径（编译时用 `-ffile-prefix-map` 去掉了），在不同目录、不同机器上用相同依赖构建，得到的二进制完全一致。

## 可移植性检查

发布前专门检查了“换一台电脑或换一台 iPod 就可能装不上、编译不了”的问题。

**已解决：**

| 问题 | 处理 |
|---|---|
| 中文字体由本机 `/Library/Fonts` 下的字体生成，别的电脑上没有 | 字体随项目附带（`assets/fonts/`，Apache-2.0），由 `make` 自动生成 |
| btstack 打了本地补丁，用官方源码编译出来蓝牙无法工作 | 补丁收进 `NanoNET/patches/`；`fetch_deps.py` 会自动打补丁，构建时没打补丁会直接报错并给出命令 |
| 第三方库版本不固定 | `deps.txt` 固定每个库的提交号，`fetch_deps.py` 按提交号拉取 |
| 构建规则、libc 依赖仓库根目录的文件，单独拿出项目无法编译 | 全部收进 `NanoNET/platform/`，只依赖 NanoNET 目录和第三方源码 |
| 二进制里嵌有编译机的绝对路径（含用户名） | 编译时去掉路径前缀，并已核对发布文件中不含本机路径 |
| 打包脚本依赖 NanoApps 的 Python 虚拟环境 | 有虚拟环境就用，没有就用系统 `python3`（打包需要 pyelftools 和 Pillow，生成字体需要 Pillow） |
| 中文字体放在 NanoNET 的目录里，两个项目混在一起 | 改放 `/Library/NanoNCM/` |
| app 启动后要靠开发脚本才会自动连网 | NetEase app 启动时自动重连上次配对的手机，首页实时显示连接状态 |
| 开发用的文件路径混用 `/Data/NanoNet` | 统一放到 `/Data/NetEase/`（`dev.txt`、`dev_screen.txt`，仅开发时使用，不存在时没有任何影响） |

**没有绑定具体设备的部分：**

- **登录。** 登录凭据和设备 ID 在每台 iPod 上扫码登录时生成，不随安装包分发。
- **蓝牙。** 配对记录、手机地址和 IP 都在运行时获取，代码里没有写死。
- **缓存。** 缓存和下载目录在第一次使用时自动创建。

**仍然存在的限制（与具体设备无关，但限定了运行环境）：**

- **只支持固件 1.1.2。**
  - NanoNET 的蓝牙接管、NanoNCM 的按键钩子（`0x0823e520`）、电源监听（`TPodPower`，`0x0841cfc8`）和系统函数调用，都使用该固件里的固定地址。
  - 2012 款和 2015 款 iPod nano 7 用的是同一个 1.1.2 固件，两款都实测过。
- **安装包与 NanoApps 运行时 ABI 绑定**（当前为 ABI 2）。NanoApps 运行时 ABI 变化后，需要用对应版本的 NanoApps 重新构建。

## 已知问题

- **证书不校验。** TLS 不校验服务器证书（设备上没有 CA 证书库），登录凭据虽然加密传输，但无法防御中间人攻击。请只通过自己信任的手机热点使用。
- **磁盘模式后卡死。** 蓝牙被 NanoNET 占用时，如果 iPod 进入 USB 磁盘模式（连接电脑、同步），之后再打开 app 会导致 iPod 卡死。用作磁盘后请先重启 iPod，详见 NanoNET 的说明。
- **下载队列不保存。** 下载队列只保存在内存中，重启后未完成的下载需要重新添加。已下载完成的歌曲不受影响。
- **网络会让给播放。** 正在播放某首歌、同时又在下载同一首时，下载会让出网络，等播放把这首歌缓冲完后再继续。

## 致谢与许可

- **请求加密：** 参考了 [NeteaseCloudMusicApi Enhanced](https://github.com/neteasecloudmusicapienhanced/api-enhanced)（MIT）中 `util/request.js` 和 `util/crypto.js` 的实现。
- **运行平台：** [NanoApps](https://github.com/nfzerox/NanoApps)（MIT）。
- **联网：** [NanoNET](https://github.com/NGF-ME/NanoNET)，所用第三方组件及其许可见 NanoNET 的 README。注意其中 btstack **只允许非商业使用**。
- **音频解码：** [minimp3](https://github.com/lieff/minimp3)（CC0）、[dr_libs](https://github.com/mackron/dr_libs) / dr_flac（公共领域 / MIT-0）。
- **加解密：** [Mbed TLS](https://github.com/Mbed-TLS/mbedtls)（Apache-2.0）。
- **字体：** Droid Sans Fallback（Google，Apache-2.0）。

NanoNCM 自身代码采用 [Apache License 2.0](LICENSE) 许可，另见 [NOTICE](NOTICE)。所用第三方组件的许可证全文见 [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md)，发布包里也附带了这个文件。

- **发布包只能非商业使用。** 发布包里带有 NanoNET，而 NanoNET 链接了 btstack，所以除非另行取得 btstack 的商业授权，发布包只能用于非商业目的，也只能以非商业方式再分发。
- **许可证只管本项目的代码。** Apache-2.0 只授权本项目自己的代码，不涉及网易云音乐的服务、接口或音乐内容。

再次提醒：本项目仅供学习研究使用。
