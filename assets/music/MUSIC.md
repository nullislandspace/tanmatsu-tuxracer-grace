# The music

Five Impulse Tracker modules, taken from the original Tux Racer data
package (`tuxracer-data-0.61/music/`), all composed by **Joseph Toscano**
(`scarjt@pcom.net`), according to the `music/readme` that ships with that
package. Nothing else is credited there, and the data package carries no
licence file of its own.

The badge never sees a `.it` file. `tools/it2mp3.py` renders each module
to 22050 Hz / s16 / stereo MP3 at build time, which is exactly the format
`se_audio_mixer.h` wants, so the mixer task only has to decode.

    make music            # regenerate assets/music/*.mp3 from the .it sources
    python3 tools/it2mp3.py --check   # fail if they are stale

`--src` points at the original package; it defaults to
`../tuxracer/tuxracer-data-0.61/music`. That directory is not part of this
repository and building does not need it -- what ships is the MP3s.

| file | used for | length |
| --- | --- | --- |
| `start1-jt.mp3` | splash, start screen | 22 s |
| `options1-jt.mp3` | credits, menus | 17 s |
| `race1-jt.mp3` | intro, racing, paused | 51 s |
| `race2-jt.mp3` | racing (alternate) | 69 s |
| `wonrace1-jt.mp3` | game over | 16 s |

OpenMPT plays a module once through and its loop points are not carried
into the MP3, so the race tracks are looped by the game instead
(`se_mp3_config_t.loop`).

## License

Both packages come from the same upstream project,
[tuxracer on SourceForge](https://sourceforge.net/projects/tuxracer/),
which is published as **GPLv2**. The code headers say "either version 2 of
the License, or (at your option) any later version"
(`tuxracer-0.61/COPYING`), so this port is **GPL-2.0-or-later**, which is
also what `metadata/metadata.json` declares. The data package carries no
licence file of its own and is taken to be under the same terms.

Attribution, from `tuxracer-0.61/AUTHORS`: Tux Racer is a Sunspire Studios
production (game creator and programmer Jasmin Patry); these five tracks
were composed by Joseph Toscano, the courses here include Ingo Ruhnke's and
Julien Canet's, and the sound effects were contributed by James Barnard.
