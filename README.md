# FFmpeg-Player
A simple video player on Windows platform, made with C++ and FFmpeg

## IMPORTANT - How to compile

Compile [FFmpeg](https://git.ffmpeg.org/ffmpeg.git) with x64/Release first, put all head files into `FFmpeg-Test/ffmpeg/include`, put all static linked libraries into `FFmpeg-Test/ffmpeg/lib`.

Next, select `Project Properties - C/C++ - General - Additional Include Directories`, add `<PROJECT-DIR>/FFmpeg-Test/ffmpeg/include`.

Then, select `Linker - General - Additional Library Directories`, add `<PROJECT-DIR>/FFmpeg-Test/ffmpeg/lib`.

After that, if you did it right, you can compile it with x64/Release mode now.

## How to customize

Open `Resource`, select `FFmpeg-Test.rc`, expand `String - String Table`.

### Open with a file

Modify `IDS_ACCEPT_FILE` to `true`, then compile it again, you can open the program with a video file.

### Open without any file - Embedded Player

In `FFmpeg-Test.rc`, there is a `RCDATA`, this is the binary file of the video.

Replace the `video.mp4` to yours, modify `IDS_ACCEPT_FILE` to `false` (optional), compile it.

### Playback mode

Modify `IDS_TITLE` to your own window title, Set `IDS_LOOP` to true to play in a loop (otherwise press the space bar to replay after playing).
You can also modify the source code to customize it on a deeper level.


野生坤坤没头像制作 - Made by Yeskunkun!
GPL3 许可证约束
