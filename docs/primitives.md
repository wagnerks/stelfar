# The engine's primitives: what it knows of a world

The engine knows physical primitives, never the things of a world made of them. A sky, a lake, a planet's air, a
nebula, a shelter, the wind are an application's: it builds each of them from the primitives below and keeps its own
rules (a time of day, a weather, a painted look) on its side. The engine has no word for any of them, so a game on a
flat map and a game of planets one lands on use the same parts.

This page is the design those parts follow. Each section says what the primitive is, who owns which half of it, and
what took its place.

## Lights

A light is an entity: a `LightSourceComponent` and a `TransformComponent`. A directional light (`DIRECTIONAL`) shines
along its transform's -Z; a sun and a moon are two of them, placed, coloured and dimmed by the application each frame
(the engine has no time of day). Any number of directional lights light the scene and the media.

The brightest directional light that casts shadows (`mWithShadows`) is the key light: the cascaded shadows are cast from
it (`CascadedShadowPass`, on an entity of its own that turns with it), as dark as its `shadow_strength`. The others light
the scene unshadowed, and so does one that casts none however bright it is -- a flash of lightning never takes the
shadows from the moon. A sun setting under a rising moon hands the shadows over by itself, as the moon grows the
brighter.

A point light or a spot may have a size (`mSize`, `size` in a scene: metres, the radius of the ball it shines from): what
it draws on a wet or polished surface is that wide and as much dimmer, not a point (`cookTorranceBall`). Its shadow and
how its light falls stay a point's.

The engine makes no light of its own. A scene with none is lit by its environment alone.

## Environment

The environment is the light that comes from every direction at once: a radiance over the whole sphere of directions.
An application gives it as a function, radiance(direction), and a number it raises when that function would answer
otherwise (`Render::Environment::set`, given again when it changes). The engine bakes the function into a radiance map over the whole sphere
(octahedral, so straight down is as fine as straight up), on its workers, at most a few times a second, and draws
everything that reads the environment from that map: the background where nothing is drawn, the ambient light and the
reflections (`IblBaker`), the media's light from all round.

The map is as fine as `set` is told: 128 texels each way unless it says otherwise, enough for a sky's gradients. What has
detail to be seen in the background or in chrome wants more, at the price of the bake and of memory: 1024 for a photograph.

`Render::Environment::photograph` reads one: an `.hdr` panorama by longitude and latitude, as an environment, with the sun
taken out of it as a directional light's direction and colour. The application gives both:

```cpp
if (const auto sky = Render::Environment::photograph("skies/sunset.hdr")) {
	Render::Environment::set(sky->radiance, sky->size);
	// a directional light shining from sky->toSun, its colour sky->sun
}
```

What the environment holds is as far as the sky unless the application says where it stands. A picture taken in a room or an
alley has a box: `Render::Environment::setRoom({ eye, low, high })` -- where it was taken from and the box's corners. What
mirrors it inside the box then shows a lamp over the puddle it hangs over; without it every mirror shows the picture as it was
seen from its own middle. Where the screen shows what is mirrored, its own reflections (SSR) take the environment's place: the
ray is followed through the depth by blocks, so nothing on its way is missed, and what it meets is blurred by how rough the
face is and how far off it stands. `Graphics/ssr faintest` says how little a face may mirror and still be given one.

A white matte surface under an even environment is as bright as the environment, so what stands before it is lit as it
is. `Graphics/matte light` is how many times that matte surfaces take, 1 unless the application says otherwise; what mirrors
is left alone.

What used to be numbers of an environment component is the application's to apply inside its function or elsewhere:
- the sky's colour, the ground's bounce under the horizon, a grey overcast: inside radiance(direction);
- how much of the sun gets through the air: the sun light's own colour and intensity;
- the exposure: `RenderData::exposure`, which a frame input scales;
- what is bright in a dark picture: the exposure follows the mean of the log of the brightness, which a lit face or a fire at night
  hardly moves, so they burnt out. Params `Graphics/exposure bright` is the share of the bright places' brightness (the root of the
  mean square) the eye is used to at the least; the mean leads wherever the light is even, by day. 0, the mean alone, unless the application says otherwise;
- what shines into the eye: `RenderData::seen` (`Render::SeenLights`), which a frame input fills. A lamp in the face is a few pixels
  of the picture and moves its mean brightness by nothing: given here, with what falls of it on the eye, it lays a veil over the
  picture round itself and the eye adapts to it. There too: how fast the eye follows more light and less, and what the pupil adds
  meanwhile. Empty, the eye follows the picture alone, both ways at `Graphics/adaptation speed`;
- mist and haze: media.

## Media

A medium is a volume of matter light passes through and scatters off: `MediumComponent` on an entity whose transform
places it. Its shape is one of
- a shell: between an inner and an outer radius round the transform's origin, even (a planet's air round its ground,
  a dome of smoke);
- a layer: everything on the positive side of the plane through the origin across the transform's local +Y, thinning
  away from it over its scale height, even with none (a valley's mist, a sea's haze: the plane need not be level); past
  the edge of what is drawn the background under the plane is seen through as much of it as at the horizon;
- a box: the transform's unit cube, even throughout (the water a body of water holds, a room's smoke).

Its matter: scattering and absorption per metre and a colour, the phase's
anisotropy, and, if any, a noise that varies its density (a scale in metres, a strength, and a velocity the pattern
drifts at, in world metres a second). Every medium is lit by every directional light (by its shadow where it has one)
and by the environment, and all of them are integrated by one pass (`MediaPass`, `media.fs`) the same way. An
application that needs a density no shape gives defines `sfeUserMedium` (`sfe_user_medium.glsl`).

The shafts of light among what casts shadows (`VolumeLightPass`, `volumetric.fs`) stand in the same media
(`Render::Media::gather`): they are as thick as the haze a ray goes through, times `Graphics/vol density`, and there are
none where there is no medium. A density of `sfeUserMedium`'s own is not in them.

## Transparent layer

What lets the picture behind it through is drawn by one pass, `TransparentPass`, nearest last: a material that
reads the scene's colour and depth behind it (`sfe_transparent.glsl`) is a glass, a water surface, a clear drop. A
water body is a mesh with such a material and a box medium for what is under its face.

## Ambient visibility

How much of the environment's light reaches a point is one share in the lighting (`deferred_shading.fs`), the product
of what keeps the sky out, each for its own scale:
- enclosures (`RenderData::ambient`, `AmbientVolumes`): convex volumes of up to six planes, each with how much of the
  light it lets in and over how far its edge softens (a tent, a shed, a cave's mouth), given by the application each
  frame (`frameInputs`);
- what stands over the point (`SkyCoverPass`, its rays `SkyCoverRaysPass`): within the map's reach round the eye, a
  wood's crowns over its floor, looked for along rays round the up;
- and the surface's own, apart from the sky: what stands next to it on the screen (`SSAOPass`, gathered over `AO/frames`
  frames before its blur: `ssao_history.cs`) and its material's occlusion map.

The eye's exposure takes the same share where it stands (`SkyCoverPass::kEye`: what stands over the eye and the
enclosures round it, to the power of the stops the eye does not make up), eased with its adaptation. The pass is there
while either keeps some sky out; with only enclosures its map stays empty.

What lies on the eye itself -- a haze, a dirty visor -- is drawn over the picture but is nothing the eye gets used to: the
pass that lays it draws into a picture of its own, and tells the frame the one without it (`FinalPass::kMetered`), which
the exposure goes by. Drawn into the resolved picture itself it would be in the next frame's too: that one is the temporal
resolve's history.

## Particles

A particle is let go with a look (`Particles::Look`), drawn where the look needs it:
- `Chip`: a small lit solid, into the G-buffer, lit as the scene is;
- `Mote` (a soft puff: round, curled by drifting noise as smoke is, or of an outline of the application's) and `Spark`
  (a glowing speck streaked along its way): over the resolved picture after TAA, which would smear what crosses a pixel
  a frame to nothing (`ParticleSpritePass`);
- `Drop`: a blob of a liquid, laid into one field the picture's size so that drops near each other run together into
  one body (`ParticleLiquidPass`); what of it stops the light into the G-buffer, the clear of it over the picture after
  TAA (`ParticleClearLiquidPass`).

They are not the transparent layer's: that is drawn before TAA, and its things one by one.

A field of specks round the camera (`Particles::field`: dust in the air, a swarm, rain) is drawn with the motes and the
sparks, in the same draw: nothing of it is stored or moved, each speck worked out where it is drawn from its number,
the time and the field's words by the application's hook (`sfeUserFieldSpeck`, `sfe_user_speck.glsl`). Every speck,
the particles' and the fields', is laid out, lit and faded into what is behind it alike (`sfe_speck.glsl`): its own
glow, and what it gives back of the key light where its shadows let it, of the sky, and of the lamps and the other
directional lights (`Render::sceneLights`, as the lit scene has them), spread evenly or forwards as a speck in the air
scatters it. A field is drawn from the frame it is given, whether or not a particle was ever let go
(`Particles::anyToShow`).

## Scatter

Things scattered over a heightfield (`Render::Scatter`) grow on the first entity with a `ScatterComponent` and a
`HeightfieldComponent`, each with the layers it names, placed by its heights; they grow along the ground's normal.

## Fields

A field is a value every point of space has: `FieldComponent` on an entity, with a role and a shape:
- uniform: one vector everywhere (a flat world's gravity, a steady wind);
- radial: towards (or away from) the transform's origin, scaled by distance as the field asks (a planet's gravity).

The roles the engine reads are `Gravity` (and from it the local up, against it) and `Wind`. `SFE::Fields::at(role,
point)` answers on the CPU. The physics takes the gravity at the world's middle for every body (Jolt has one gravity a
world): a uniform field whole; with none, the Earth's, 9.81 m/s² down. The wind, the media's layers and the levels
the application reads (`Fields::levelWind`) take their up from it; with no gravity field the up is +Y.
