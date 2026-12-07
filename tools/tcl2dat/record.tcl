# Tcl recorder for tools/tcl2dat.py.
#
# Nothing in the original .tcl files is edited or re-parsed here: they are
# sourced exactly as they ship. What changes is the environment -- every tux_*
# command that the game registers in its Tcl interpreter is replaced by a proc
# that appends one tab separated record to stdout. Python turns those records
# into the flat asset files the badge reads, so no Tcl interpreter has to exist
# on the device.
#
# A record is:  kind<TAB>key=value<TAB>key=value...
# Keys keep no leading dash, list values are space joined, paths are absolute.
#
# Usage:
#   tclsh tools/tcl2dat/record.tcl <data-dir> <course> <condition>
#
# <course> is relative to courses/, so a contributed course is contrib/nebula.
# <condition> is what tux_get_race_conditions returns, which picks which of
# sunny_light.tcl, foggy_light.tcl or night_light.tcl courseinit.tcl sources.

set ::tcl2dat(src) [file normalize [lindex $::argv 0]]
set ::tcl2dat(course) [lindex $::argv 1]
set ::tcl2dat(condition) [lindex $::argv 2]
set ::tcl2dat(tree_index) -1
set ::tcl2dat(item_index) -1

proc rec {args} {
    puts [join $args "\t"]
}

proc flat {value} {
    # Normalize whitespace: a braced Tcl list like { 0.85 0.9 1.0 } keeps the
    # spaces the author typed, and a record field may not contain a tab.
    set out {}
    foreach item [split [join $value { }]] {
        if {$item ne ""} {
            lappend out $item
        }
    }
    return [join $out { }]
}

# Resolve a course relative path the way the game would: against the pwd the
# sourcing script was running in.
proc abspath {path} {
    return [file normalize $path]
}

# Turn a -key value / -flag argument list into key=value fields. Which names
# are flags has to match the C callbacks exactly, because a flag does not
# consume the argument after it and getting that wrong shifts every value that
# follows. -polyhedron is dropped: the port draws billboards and collides with
# bounding spheres, so the tree polyhedra are not used at all.
proc kv {arglist {flags {}} {skip {}}} {
    set out {}
    set i 0
    set n [llength $arglist]
    while {$i < $n} {
        set key [lindex $arglist $i]
        set name [string trimleft $key -]
        if {[lsearch -exact $skip $key] >= 0} {
            incr i 2
            continue
        }
        if {[lsearch -exact $flags $key] >= 0} {
            lappend out $name 1
            incr i
            continue
        }
        lappend out $name [flat [lindex $arglist [expr {$i + 1}]]]
        incr i 2
    }
    return $out
}

#
# Course parameters, mirroring course_load.c
#
proc tux_course_name {name} {
    rec course_name value=$name
}

proc tux_course_author {author} {
    rec course_author value=$author
}

proc tux_course_dim {width length args} {
    if {[llength $args] == 2} {
        foreach {play_width play_length} $args break
    } else {
        set play_width $width
        set play_length $length
    }
    rec course_dim course_width=$width course_length=$length \
        play_width=$play_width play_length=$play_length
}

# course_load.c reset_course(): angle 20, 50x130 m, base height 127.
proc tux_angle {angle} {
    rec course_angle value=$angle
}

proc tux_elev_scale {scale} {
    rec elev_scale value=$scale
}

proc tux_base_height_value {value} {
    rec base_height_value value=$value
}

proc tux_start_pt {x z} {
    rec start_pt x=$x z=$z
}

proc tux_friction {ice rock snow} {
    rec friction ice=$ice rock=$rock snow=$snow
}

proc tux_elev {path} {
    rec elev value=[abspath $path]
}

proc tux_terrain {path} {
    rec terrain value=[abspath $path]
}

proc tux_trees {path} {
    rec trees value=[abspath $path]
}

proc tux_ice_tex {path} {
    rec terrain_tex kind=ice value=[abspath $path]
}

proc tux_rock_tex {path} {
    rec terrain_tex kind=rock value=[abspath $path]
}

proc tux_snow_tex {path} {
    rec terrain_tex kind=snow value=[abspath $path]
}

proc tux_tree_size {diam height} {
    rec tree_deprecated kind=size diam=$diam height=$height
}

proc tux_tree_tex {name} {
    rec tree_deprecated kind=texture texture=$name
}

# kv returns a flat name value name value list, which array set can consume
# directly; to_eq turns the same list into the key=value fields of a record.
proc to_eq {data} {
    set out {}
    foreach {k v} $data {
        lappend out $k=$v
    }
    return $out
}

proc pick {data key default} {
    array set found $data
    if {[info exists found($key)]} {
        set value $found($key)
    } else {
        set value $default
    }
    unset found
    return $value
}

# Some callbacks accept two spellings for the same option (item_spec_cb takes
# -colour or -color). pick_any returns the first key that is present.
proc pick_any {data keys default} {
    array set found $data
    set value $default
    foreach key $keys {
        if {[info exists found($key)]} {
            set value $found($key)
            break
        }
    }
    unset found
    return $value
}

# Defaults are the ones tree_props_cb and item_spec_cb fill in before parsing.
# They matter: a tree type with no -colour is white, and white is also tree1's
# registered colour, which changes which pixels become which object.
proc tux_tree_props {args} {
    set data [kv $args {} {-polyhedron}]
    incr ::tcl2dat(tree_index)
    rec tree_type index=$::tcl2dat(tree_index) \
        name=[pick $data name {}] \
        diam=[pick $data diameter 2.0] \
        height=[pick $data height 4.5] \
        vary=[pick $data size_varies 0.5] \
        colour=[pick $data colour {255 255 255}] \
        texture=[pick $data texture {}]
}

proc tux_item_spec {args} {
    set data [kv $args {-nocollision -nocollect -reset_point} {}]
    set nocollision [pick $data nocollision 0]
    if {[pick $data nocollect 0] == 1} {
        set nocollision 1
    }
    set reset [pick $data reset_point 0]
    if {$reset == 1} {
        # item_spec_cb: a reset point is never collectable either.
        set nocollision 1
    }
    incr ::tcl2dat(item_index)
    rec item_type index=$::tcl2dat(item_index) \
        name=[pick $data name {}] \
        diam=[pick $data diameter 0.8] \
        height=[pick $data height 0.5] \
        above_ground=[pick $data above_ground 0.0] \
        colour=[pick_any $data {colour color} {255 255 255}] \
        texture=[pick $data texture {}] \
        normal=[pick $data normal {}] \
        collectable=[expr {$nocollision ? 0 : 1}] \
        reset_point=$reset
}

proc tux_tree_poly {vertices polygons} {
    rec tree_deprecated kind=poly
}

#
# Textures, lights, fog and particles
#
proc tux_load_texture {name path args} {
    set alpha 0
    if {[llength $args] >= 1} {
        set alpha [lindex $args 0]
    }
    rec texture name=$name value=[abspath $path] alpha=$alpha
}

proc tux_bind_texture {name texture} {
    rec bind name=$name texture=$texture
}

proc tux_bgnd_img {path} {
    rec texture name=background value=[abspath $path] alpha=1
}

proc tux_course_light {index args} {
    rec light index=$index {*}[to_eq [kv $args {-on -off}]]
}

proc tux_fog {args} {
    rec fog {*}[to_eq [kv $args {-on -off}]]
}

proc tux_particle_colour {args} {
    rec particle_colour value=[flat $args]
}

proc tux_particle_color {args} {
    tux_particle_colour {*}$args
}

#
# Music and sounds. The originals name .it modules and .wav samples; the port
# ships MP3 music and raw 22050 Hz samples converted from those files, so only
# the event to sample mapping matters here.
#
proc tux_load_music {name path} {
    set file [abspath $path]
    rec music name=$name value=$file
    return [expr {[file exists $file] ? 1 : 0}]
}

proc tux_bind_music {screen name loop} {
    rec music_bind screen=$screen name=$name loop=$loop
}

proc tux_load_sound {name path} {
    set file [abspath $path]
    rec sound name=$name value=$file
    return [expr {[file exists $file] ? 1 : 0}]
}

proc tux_bind_sounds {event args} {
    rec sound_bind event=$event names=[flat $args]
}

# Fonts are recorded but not used: the badge draws HUD text with the Hershey
# vectors SynthEngine already provides, not with the trebuchet .tfm glyphs.
proc tux_load_font {args} {
    rec font_load {*}[to_eq [kv $args]]
}

proc tux_bind_font {args} {
    rec font_bind {*}[to_eq [kv $args]]
}

#
# Config parameters the scripts read back. game_config.c default for
# forward_clip_distance is 75, and the *_light.tcl files use it as the far end
# of the fog, which is also the port's draw distance.
#
set ::tcl2dat(params,forward_clip_distance) 75

proc tux_get_param {name} {
    if {[info exists ::tcl2dat(params,$name)]} {
        return $::tcl2dat(params,$name)
    }
    error "record.tcl: no default known for tux_get_param $name"
}

proc tux_set_param {name value} {
    set ::tcl2dat(params,$name) $value
    rec param name=$name value=$value
}

proc tux_get_race_conditions {} {
    return $::tcl2dat(condition)
}

proc tux_key_frame {args} {
    rec keyframe value=[flat $args]
}

#
# Course pool and the event / cup / race tree
#
proc tux_open_courses {courses} {
    foreach spec $courses {
        rec open_course {*}[to_eq [kv $spec]]
    }
}

proc tux_events {events} {
    set event_index 0
    foreach event $events {
        set cups {}
        set scalars {}
        foreach {key value} $event {
            if {$key eq "-cups"} {
                set cups $value
            } else {
                lappend scalars $key $value
            }
        }
        rec event index=$event_index {*}[to_eq [kv $scalars]]

        set cup_index 0
        foreach cup $cups {
            set races {}
            set scalars {}
            foreach {key value} $cup {
                if {$key eq "-races"} {
                    set races $value
                } else {
                    lappend scalars $key $value
                }
            }
            rec cup index=$event_index:$cup_index \
                {*}[to_eq [kv $scalars]]

            set race_index 0
            foreach race $races {
                rec race index=$event_index:$cup_index:$race_index \
                    {*}[to_eq [kv $race]]
                incr race_index
            }
            incr cup_index
        }
        incr event_index
    }
}

#
# Run. cd into the data directory first, because tuxracer_init.tcl records
# [pwd] as tux_data_dir and every later script navigates relative to it -- the
# same thing the game does when it starts up.
#
if {$::tcl2dat(src) eq "" || $::tcl2dat(course) eq "" || $::tcl2dat(condition) eq ""} {
    error "usage: tclsh record.tcl <data-dir> <course> <condition>"
}
if {![file isdirectory $::tcl2dat(src)]} {
    error "no such data directory: $::tcl2dat(src)"
}

cd $::tcl2dat(src)
rec phase value=init

source tuxracer_init.tcl

rec phase value=course
rec course slug=$::tcl2dat(course) condition=$::tcl2dat(condition)

set course_dir [file normalize $::tcl2dat(src)/courses/$::tcl2dat(course)]
if {![file isdirectory $course_dir]} {
    error "no such course directory: $course_dir"
}
cd $course_dir
source course.tcl

rec done value=ok
