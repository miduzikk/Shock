# Shock
Cross-platform optical disc media emulator (DVD-Video, CD+G) written from scratch without legacy libraries.


~~Multi-platform DVD-Video emulator that NOT based on libdvdnav, libdvdread etc.~~ \
After a lot of time, this player now supports many other optical media formats!


# Current progress
<table>
  <tr>
    <td align="center">
      <img src="screenshots/larakroft.png" alt="Lara Croft: Action Adventure" width="350" /><br />
      <sub><b>Lara Croft: Action Adventure</b></sub>
    </td>
    <td align="center">
      <img src="screenshots/karaoke.png" alt="BBK Karaoke disc" width="350" /><br />
      <sub><b>BBK Karaoke disc that uses subpictures</b></sub>
    </td>
  </tr>
</table>

# Info
Created with ImGui and SDL2.

I'm targeting to create the first open-source and non-commercial DVD-Video player that can run every single disc without any bugs.
For now, this player can draw menus, subpictures (subtitles), execute every DVD VM instruction and more more more.

# AI warning
I wrote this README without AI, every specification from specifications/ folder converted to text by me, thanks http://www.mpucoder.com/DVD/

Code written WITH AI!
DVD-Video research discovered by me.

# Requirements
### Ubuntu / Debian
```bash
sudo apt install build-essential make pkg-config \
  libsdl2-dev \
  libavformat-dev libavcodec-dev libswscale-dev libswresample-dev libavutil-dev \
  zlib1g-dev libgl1-mesa-dev
```

### Arch Linux
```bash
sudo pacman -S base-devel pkgconf sdl2 ffmpeg zlib mesa
```

### Fedora
```bash
sudo dnf install gcc-c++ make pkgconf \
  SDL2-devel \
  ffmpeg-devel \
  zlib-devel mesa-libGL-devel
```
Build with make. Windows - coming soon, use Windows versions from RELEASES

# Controls
You can also control menus with your mouse.
```
Arrows: up/down/left/right
Enter: OK
Numbers (0-9): 0-9
```

# Goals
In future, I want to port this player to Android, iOS (maybe), PlayStation 2 (for non-interlaced video mode, for cool quality) and many other crazy devices. At first, I want to reach 100% compability with discs. 
