# xntfs - Open-source NTFS read/write for macOS

> Copy files to your Windows NTFS drive in Finder without opening xntfs. Enable the extension once in System Settings and macOS can mount supported drives when you plug them in.

<a href="https://apps.apple.com/app/xntfs/id6782636021"><img src="https://tools.applemediaservices.com/api/badges/download-on-the-app-store/black/en-us?size=250x83" alt="Download xntfs on the App Store" height="44"></a>

![xntfs showing a Boot Camp volume and an NTFS disk image](assets/xntfs-screenshot.png)

## What is xntfs?

Your Mac can usually read a Windows NTFS drive but can't save files to it. With xntfs, you can drag a folder of photos onto a USB drive in Finder, or edit a document on an external SSD and save it straight back to the disk.

FSKit is Apple's built-in way for macOS to use file system extensions. The system calls the xntfs extension directly when it needs to read or write the drive. You don't have to launch the main app at login or leave it running in the background.

## Why use xntfs?

- **Small install.** The Mac App Store lists version 1.1.3 at 1.1 MB. The extension includes the ntfs-3g engine, with no separate macFUSE or kernel extension to install. [App Store listing](https://apps.apple.com/us/app/xntfs/id6782636021)
- **Drive details when you need them.** Open xntfs to see which driver mounted a disk, check why it might be read-only, or troubleshoot extension setup.
- **Intel and Apple silicon.** The project builds for both `x86_64` and `arm64`.
- **Open source.** The code, build scripts, tests, privacy policy, and compatibility notes are available in this repository.

## Who is it for?

xntfs is for people who share NTFS hard drives, SSDs, or USB sticks between Mac and Windows. It also supports Boot Camp volumes and NTFS disk images.

## Typical workflow

1. Install xntfs and enable `ntfs3g` in macOS System Settings under File System Extensions.
2. Connect an NTFS drive. When macOS selects the xntfs extension, it mounts the drive even if the main app is closed.
3. Open the drive in Finder, copy your files, and eject it as usual.

If the drive was already mounted read-only, enabling the extension won't switch that mount. Open xntfs to check the driver in use and see the steps for your macOS version. For disk images, see the table below.

## macOS support

| macOS | Mounting workflow |
|---|---|
| macOS 15 | The built-in NTFS driver may take priority. xntfs provides a per-volume, copyable Terminal command for the user to run when an xntfs mount is needed. |
| macOS 26 | Supported devices can auto-mount after enablement. Use Disk Utility for manual mounts and image attachment. |
| macOS 27 | Adds in-app mounting through the newer FSKit and Disk Arbitration APIs, including raw single-volume NTFS images. |

The minimum deployment target is macOS 15.4. The exact workflow depends on the macOS version, extension state, device type, and whether the underlying media is writable.

## Scope and limits

- The App Store build includes a signed file system extension. Enable it in System Settings before first use. Builds from source also require signing.
- A physical medium or disk image attached read-only remains read-only; changing the file-system driver cannot make read-only media writable.
- macOS 27 in-app image mounting currently targets raw, single-volume NTFS images. Partitioned or compressed images should be opened in Disk Utility first.
- xntfs provides a read-only mount preflight. It is not a full filesystem repair or recovery tool.
- NTFS-compressed data streams can be read, but writable opens, size changes, and changes to compressed extended attributes are currently rejected before modifying data. Creating an extended attribute that would inherit NTFS compression is also rejected. A new file in a compression-marked directory may be left empty after its writable open is rejected. Ordinary uncompressed files, including ZIP/RAR archives, remain writable. Rename and whole-file deletion remain available. This restriction avoids known partial-write and full-disk recovery gaps; it does not repair existing damage.
- Existing AppleDouble `._` metadata is not automatically migrated or deleted. See the Finder metadata notes below before migrating files.

## Finder metadata

The current source stores extended attributes, including Finder tags and resource forks, in same-named NTFS alternate data streams. Existing `._` files are not automatically migrated or deleted. Read the [Finder metadata and migration notes](docs/fskit-feature-alignment.md) before upgrading or migrating data.

## xntfs and commercial NTFS tools

Mac users may also come across commercial products such as [Microsoft NTFS for Mac by Paragon Software](https://www.paragon-software.com/home/ntfs-mac/) and [Microsoft NTFS for Mac by Tuxera](https://ntfsformac.tuxera.com/). xntfs takes a different approach: it is an open-source project built around Apple's FSKit and the ntfs-3g engine. It is independent and is not affiliated with Apple, Microsoft, Paragon Software, Tuxera, or the ntfs-3g maintainers.

## Related project

[xlinuxfs](https://github.com/HuanchuanTech/xlinuxfs) brings read/write support for ext2/3/4, XFS, and Btrfs to macOS through FSKit and the Linux Kernel Library (LKL). xntfs focuses on NTFS; xlinuxfs focuses on Linux file systems. Both projects use FSKit and avoid macFUSE.

## Documentation

- [Architecture and code structure](docs/architecture.md)
- [Build and development](docs/build.md)
- [FSKit feature alignment and validation](docs/fskit-feature-alignment.md)
- [macOS 15 compatibility](docs/macos15-compatibility.md)
- [macOS 27 support](docs/macos27-support.md)
- [Issue #7 validation](docs/issue-7-validation.md)
- [Privacy policy](PRIVACY.md)

## Open source

- [Source code and issues](https://github.com/HuanchuanTech/xntfs)
- [GPLv2 license](LICENSE)

xntfs is an independent project. NTFS is a Microsoft file-system format, and the names Apple, Microsoft, Paragon, Tuxera, and ntfs-3g belong to their respective owners.
