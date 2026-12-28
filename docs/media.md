# Media and ambient volumes

## Participating media

Fog, haze, smoke, the water in a lake: a volume of matter that light passes through and scatters off. It is a
`MediumComponent` beside a `TransformComponent`. A spherical shell round the transform, distances in metres:

```json
"MediumComponent": {
    "shape": "shell", "radius": 25, "inner_radius": 18, "density": 1,
    "scattering": 0.03, "absorption": 0.01,
    "color": [0.85, 0.92, 1.0], "anisotropy": 0.45
}
```

| Shape | What it fills |
|---|---|
| `layer` (the default) | everything on the side of the plane through the transform's origin that its +Y points to, falling to 1/e over `scale_height` metres away from it; even with a `scale_height` of 0 |
| `shell` | between `inner_radius` and `radius`, even; an `inner_radius` of 0 is a solid ball |
| `box` | the transform's unit cube, scaled and turned with it, even |

- `scattering` and `absorption` are per metre; `density` multiplies both.
- `anisotropy` is the Henyey-Greenstein phase function's, 0 for light scattered evenly.
- `noise_scale` (metres across the pattern), `noise_strength` (0 to 1) and `noise_velocity` (metres a second) vary the density.

The first 16 active media in the ECS's order are drawn. Each is cut off at the opaque depth and they are mixed by optical
depth, which is an approximation where media of different colours overlap: which of them is in front is not worked out.

Media are drawn at full resolution before the transparent surfaces, so what refracts sees them lit, and they work with
no environment. The `VolumeLight` pass prepares a smaller grid of shadowed directional light for the shafts among what
casts shadows; with `volumetric` off that grid is skipped and the media stay.

A density no shape gives is an application's own: `sfeUserMedium` in `sfe_user_medium.glsl`. So is what keeps the light from
the air: `sfeUserMediumLight` there, what the light all the media along the ray scatter is multiplied by.

## Ambient volumes

A tent, a shed, a cave's mouth: a convex volume that keeps part of the ambient light out. An application gives up to four
of them each frame from a frame input (`PassList::frameInputs`, run on the main thread before the renderer decides which
passes the frame needs), by `RenderData::ambient` and `AmbientVolumes::add`; they start empty every frame, and
`RenderData::exposure`, which a frame input may scale, starts neutral.

A volume is up to six planes in its own space. A plane `(x, y, z, w)` lets in points where `dot(xyz, local) + w` is
positive; one not used is `(0, 0, 0, 1)`, with a fade width under one. The first two values of `attenuation` are the share
of the ambient light let through inside and the width the edge fades over, in local metres when the planes' normals are of
unit length. Where volumes overlap, the lighting and the eye's exposure take the darkest.

What stands over a point and what is next to it on the screen are separate (`SkyCover`, `SSAO`):
[primitives.md](primitives.md), "Ambient visibility".
