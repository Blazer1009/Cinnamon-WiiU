# Cinnamon-WiiU

An **unofficial Wii U maintenance fork** of Cinnamon v1.3, focusing on stability, performance and GameMaker runner compatibility.

**Current development build:** v1.3.1 RC3 (Beta 30 + cleanup).

This is an independent maintenance effort for the legacy Wii U codebase, not an official Project Sunshine Native or UNDERTALE release.

- [Original Cinnamon repository](https://github.com/Project-Sunshine-Native/older-cinnamon)
- [Upstream v1.3 base commit](https://github.com/Project-Sunshine-Native/older-cinnamon/commit/552d76528183b124f504988ab7c883b0d5dc4877)
- [Current upstream project](https://github.com/Project-Sunshine-Native/cinnamon-runner)
- [Changes and known issues](CHANGELOG.md)
- [Releases](https://github.com/Blazer1009/Cinnamon-WiiU/releases)

> [!IMPORTANT]
> **Upstream repository status:** Project Sunshine Native has discontinued updates to `older-cinnamon`. Its maintainers direct users, new forks and upstream issue reports to [cinnamon-runner](https://github.com/Project-Sunshine-Native/cinnamon-runner). See the [current upstream README and migration notice](https://github.com/Project-Sunshine-Native/older-cinnamon/blob/main/README.md).
>
> Cinnamon-WiiU deliberately remains based on legacy v1.3 to maintain that specific Wii U release. This fork is independent and is not the official successor to Cinnamon.

## What's improved

- Fixed previously invisible Muffet attacks.
- Improved music streaming and reduced SD card access during gameplay.
- Approximately 45 minutes of freeze-free Beta 30 hardware testing.

- VM memory ownership and performance improvements.
- Snowdin room 57: reported performance increased from approximately 20 FPS to 27.22 FPS.
- Corrected repeating water-entry sound in Waterfall.
- Corrected the Mad Dummy game-over reload softlock.
- Audio synchronization, renderer improvements and modern devkitPro build compatibility.

These results are based on physical Wii U testing. Intermittent hard freezes are not conclusively resolved, and the full game has not been regression-tested.

## Wii U build

The tested workflow uses Docker with the devkitPro PowerPC toolchain, GCC 16.2.0 and CMake. From the root of this branch, run:

```sh
docker run --rm -it -v "$PWD:/project" -w /project devkitpro/devkitppc:latest bash
```

Inside the container:

```sh
mkdir -p resources/wiiu/content
cmake -S . -B build/wiiu -DCMAKE_TOOLCHAIN_FILE="$DEVKITPRO/cmake/WiiU.cmake" -DCMAKE_BUILD_TYPE=Release
cmake --build build/wiiu -j4
```

The tested configuration produced `build/wiiu/undertale.wuhb` and `build/wiiu/undertale.elf`. Keep the matching ELF for diagnostics. The Docker `latest` tag can change over time; these instructions describe the configuration used during RC2 testing.

## Game files and credits

Cinnamon is a runner, not a copy of UNDERTALE. Users must provide their own lawfully obtained compatible game files. Game files and proprietary music or art are not included as release downloads.

The original Cinnamon project and its contributors retain their credits. This maintenance fork is developed and hardware-tested by Blazer1009 with AI-assisted development using ChatGPT and Claude. UNDERTALE is by Toby Fox.

The v1.3 base uses the GNU General Public License version 3; see [LICENSE](LICENSE). Modifications in this release candidate are documented in [CHANGELOG.md](CHANGELOG.md), with dated entries for each release candidate.

---

## Original upstream README (v1.3 — historical)

The following is preserved from the [v1.3 source snapshot](https://github.com/Project-Sunshine-Native/older-cinnamon/blob/552d76528183b124f504988ab7c883b0d5dc4877/README.md) for historical context. Its platform status, build instructions and community links may be outdated; use the build instructions above for this fork.

<h1 align="center">Cinnamon</h1>

<p align="center">
    <img src="icon.png" height="128px"></img>
</p>
<p align="center">
    <a href="https://discord.gg/AahyBCvVR2"><img src="https://img.shields.io/discord/1406856655920168971?color=5865F2&logo=discord&logoColor=white&label=discord"></a>
</p>

---

> [!IMPORTANT]  
> Cinnamon is not finished and will have bugs. 3DS is going through a rewrite so you cannot build at this time.

Cinnamon aims to be a open source re-implementation of GameMaker 1.4's (gms2 soon) runner for the 3DS and Wii U. This opens up lots of opportunities for games like Pizza Tower, Forager, Undertale, and Deltarune to run on the 3DS and Wii U.

Games like UNDERTALE have already been successfully ported to the Wii U and 3DS and are playable the whole way through. While only Bytecode version 16 is supported as of now, more bytecodes and features will be implemented in the future.

## Building For Wii U

You must have a proper devkitPro Wii U enviroment set up and configured for your platform.

Configure with the Wii U CMake wrapper and then build:

```bash
powerpc-eabi-cmake -S . -B build/wiiu
cmake --build build/wiiu
```

This produces `Cinnamon.elf`, `Cinnamon.rpx`, and a `.wuhb` bundle in `build/wiiu`.

## Disclaimer

Cinnamon has no association, endorsement, or any connection whatsoever with any of the software that it facilitates, and does not provide any of the software it can run by itself. In order to use Cinnamon, you will need to provide your own game files.

Photos/Videos of Cinnamon running!

Like the forest before snowdin!  
<img src="/resources/readme/screenshots/pic1.jpg" height="128px"></img>  

Undyne the Undying!!  
https://www.youtube.com/watch?v=QqKhSn0SHL8
