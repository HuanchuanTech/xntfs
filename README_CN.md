# xntfs - macOS 上的开源 NTFS 读写工具

> 在访达里往 Windows 的 NTFS 硬盘拷文件，不用先打开 xntfs。首次在「系统设置」里启用扩展后，macOS 可以在插盘时自动挂载支持的硬盘。

<a href="https://apps.apple.com/cn/app/xntfs/id6782636021"><img src="https://tools.applemediaservices.com/api/badges/download-on-the-app-store/black/zh-cn?size=250x83" alt="在 App Store 下载 xntfs" height="44"></a>

![xntfs 显示 Boot Camp 卷和 NTFS 磁盘映像](assets/xntfs-screenshot.png)

## xntfs 是什么？

Mac 通常能读取 Windows 的 NTFS 硬盘，却不能往里面存文件。用 xntfs，你可以在访达里把整组照片拖进 U 盘，也可以用熟悉的 App 打开移动硬盘里的文档，改完直接存回原处。

FSKit 是 macOS 自带的功能，让系统可以直接调用 xntfs 的扩展来读写硬盘。你不用把 xntfs 加进登录项，也不用让主程序常驻后台。

## xntfs 有什么优势？

- **安装包小。** Mac App Store 标注的 1.1.3 版本大小为 1.1 MB。扩展自带 ntfs-3g 读写组件，无需另装 macFUSE 或内核扩展。[App Store 页面](https://apps.apple.com/cn/app/xntfs/id6782636021)
- **需要时再打开控制面板。** 硬盘显示只读时，可以打开 xntfs 查看当前驱动、挂载状态和扩展设置。
- **支持 Intel 和 Apple 芯片。** 项目同时构建 `x86_64` 和 `arm64` 版本。
- **开源。** 源代码、构建脚本、测试、隐私政策和兼容性说明都在本仓库中。

## 适合哪些用户？

xntfs 适合经常用 NTFS 移动硬盘、SSD 或 U 盘在 Mac 和 Windows 之间传文件的人，也支持 Boot Camp 卷和 NTFS 磁盘映像。

## 基本使用流程

1. 安装 xntfs，并在 macOS「系统设置」的「文件系统扩展」中开启 `ntfs3g`。
2. 插入 NTFS 硬盘。macOS 选用 xntfs 扩展时会自动挂载，主程序可以关着。
3. 在访达里打开硬盘，拷入文件，用完照常推出。

如果硬盘在启用扩展之前就已经以只读方式挂载，原来的挂载方式会继续生效。此时可以打开 xntfs，查看当前驱动和适用于这版 macOS 的操作提示。磁盘映像的使用方式见下表。

## macOS 支持情况

| macOS | 挂载方式 |
|---|---|
| macOS 15 | 内置 NTFS 驱动可能优先被选中。需要使用 xntfs 时，应用会提供针对当前卷的可复制终端命令，由用户手动执行。 |
| macOS 26 | 启用扩展后支持的设备可以自动挂载；手动挂载和附加映像使用「磁盘工具」。 |
| macOS 27 | 通过新版 FSKit 和 Disk Arbitration API 支持应用内挂载，也支持原始单卷 NTFS 映像。 |

最低部署版本为 macOS 15.4。具体流程取决于 macOS 版本、扩展状态、设备类型以及底层介质是否可写。

## 支持范围和限制

- App Store 版本已包含签名的文件系统扩展，首次使用时在「系统设置」里启用即可。从源码构建则需要签名。
- 以只读方式附加的物理介质或磁盘映像仍然只能只读；更换文件系统驱动不能让只读介质变成可写。
- macOS 27 的应用内镜像挂载目前面向原始单卷 NTFS 映像；有分区表或压缩的映像应先使用「磁盘工具」打开。
- xntfs 提供只读的挂载前预检，不是完整的磁盘修复或数据恢复工具。
- NTFS 自带压缩的数据流可以读取，但暂不允许以可写方式打开、改变长度或修改压缩的扩展属性；新建属性若会继承压缩，也会在创建前拒绝。在已启用压缩的目录内新建文件，可能留下一个无法继续写入的空文件。普通未压缩文件（包括 ZIP/RAR 文件）仍可正常写入，重命名和整文件删除也保留。这项限制用于避开已知的写入失败、磁盘满时的恢复缺口，不能修复已有损坏。
- 已有的 AppleDouble `._` 元数据不会自动迁移或删除。迁移文件前请先阅读下面的 Finder 元数据说明。

## Finder 元数据

当前源码会把包括 Finder 标签和资源叉在内的扩展属性保存到同名 NTFS 备用数据流中。已有的 `._` 文件不会自动迁移或删除。升级或迁移数据前，请阅读[Finder 元数据和迁移说明](docs/fskit-feature-alignment.md)。

## xntfs 与商业 NTFS 工具

Mac 用户也可能看到 [Microsoft NTFS for Mac by Paragon Software](https://www.paragon-software.com/home/ntfs-mac/) 和 [Microsoft NTFS for Mac by Tuxera](https://ntfsformac.tuxera.com/) 等商业产品。xntfs 采用不同路线：它是一个基于 Apple FSKit 和 ntfs-3g 的开源项目。xntfs 独立开发，与 Apple、Microsoft、Paragon Software、Tuxera 或 ntfs-3g 维护者没有从属关系。

## 关联项目

[xlinuxfs](https://github.com/HuanchuanTech/xlinuxfs) 通过 FSKit 和 Linux Kernel Library（LKL）为 macOS 提供 ext2/3/4、XFS 和 Btrfs 的读写支持。xntfs 专注于 NTFS，xlinuxfs 专注于 Linux 文件系统；两个项目都使用 FSKit，不依赖 macFUSE。

## 文档

- [架构和代码结构](docs/architecture.md)
- [构建和开发](docs/build.md)
- [FSKit 能力对齐与验证](docs/fskit-feature-alignment.md)
- [macOS 15 兼容性](docs/macos15-compatibility.md)
- [macOS 27 支持](docs/macos27-support.md)
- [Issue #7 验证记录](docs/issue-7-validation.md)
- [隐私政策](PRIVACY_CN.md)

## 开源项目

- [源代码和 Issue](https://github.com/HuanchuanTech/xntfs)
- [GPLv2 许可证](LICENSE)

xntfs 是独立项目。NTFS 是 Microsoft 的文件系统格式，Apple、Microsoft、Paragon、Tuxera 和 ntfs-3g 等名称归其各自所有者所有。
