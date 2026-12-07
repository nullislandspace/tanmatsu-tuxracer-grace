/* Tux's model.
 *
 * The original built Tux out of 545 lines of Tcl scene-graph geometry
 * (data/tux.tcl): nested transform nodes, sphere-ish polyhedra, hinged
 * flippers. None of that ports usefully -- it needs the Tcl interpreter, a
 * scene-graph traversal per frame, and OpenGL's fixed-function pipeline. This
 * is a single hand-built low-poly mesh instead: ~78 triangles, drawn as flat
 * SynthEngine3D triangles, with the pose handed in by physics.
 *
 * Model space is right-handed and measured in metres, aligned to physics'
 * body basis so a vertex needs no extra rotation: +x right, +y up out of the
 * back, +z forward (the beak). Tux lies belly-down, so the belly is the -y
 * side -- which is also what picks the white faces.
 */

#pragma once

#include <stdint.h>

#include <stdbool.h>

// Draw Tux at `pos` (the belly point, see phys_display_pos) lying on the
// plane described by `basis` = right, forward, down (phys_model_basis: the
// smoothed body basis with any trick rotation folded in).
//
// `flipper_lean` is physics' turn_animation in radians: it swings the
// flippers around the body axis, standing in for the original's
// adjust_tux_joints() hinge animation.
//
// `engine_mirror` submits Tux for a left/right mirrored view: the z of every
// world position gets negated, which is what render.c does to the whole scene.
// Negating one axis is a reflection, so it flips the winding of every face.
// Swapping two corners per face undoes that, which is what keeps the back-face
// cull test and the engine lighting consistent with the mirrored camera.
void tux_draw(float const pos[3], float const basis[9], float flipper_lean,
              bool engine_mirror);
