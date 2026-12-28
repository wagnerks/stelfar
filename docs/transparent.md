# Transparent materials

What lets the picture behind it through is drawn by one pass, `Transparent`, after the media and before TAA. A material
is drawn there when its `transparent` is on: as glass, or by a fragment shader of its own.

## Glass

The default (`glass.fs`) reads the material's own maps: albedo, normal, roughness and transmission, eight different ones at
most among all the transparent materials in the scene. How much of it is glass is its `transmission` times that map:

- **1, glass.** Its `tint` and albedo filter what is seen through it, as large a share of it as its `opacity` says; it mirrors the
  environment and the sun by its `ior` and roughness. It is a wall: what is behind it stays in place. With
  a `thickness` (metres) it is a body, and bends the opaque picture behind it as far as a ray refracted at its surface
  strays over that thickness: a lens, or a crumpled film of a centimetre or two.
- **0, a surface** lit by the environment and the sun, laid over what is behind it by its `opacity`: a coloured film, a
  liquid. The sun's shadows do not fall on it.

The bends of all the bodies over a pixel are added up and the opaque picture is put through the sum once, before any glass
is drawn (`glass_bend.fs`, `glass_bent.fs`). So folds over folds bend together in any order, and none of them hides the
glass behind it or what is laid on it; that other glass itself is seen unbent. Without a body in the scene none of it is drawn.

A wall mirrors at both its sides, a body at the one the light comes in by. A `clearcoat` lies over either, smooth over the
bumps, with a roughness of its own: rough glass under a polished coat mirrors sharply. Metal lets nothing through: its share
of a material is a surface, whatever the transmission.

Every transparent mesh is drawn by its inner side and by its outer one apart, so the far wall of a vessel stays behind what
is in it, and the near one before it; one whose back is never seen (a closed one) by its outer side alone.

A glTF gives these by itself: `KHR_materials_transmission` with its texture, `KHR_materials_volume` for the `thickness`, `KHR_materials_ior`,
`KHR_materials_clearcoat`, and an alpha under one for the opacity. A `BLEND` material whose alpha is only in its texture is
cut out by it instead. What is seen through rough glass is not blurred.

## A refracting surface

A regular mesh with a `MaterialComponent`. A still water surface:

```cpp
SFE::ComponentsModule::MaterialComponent surface;
surface.transparent = true;
surface.fragmentShader = "shaders/transmission.fs";
surface.ior = 1.333f;
surface.tint = { 0.62f, 0.86f, 0.93f };
surface.opacity = 0.5f;
surface.castsShadow = false;
```

`transmission.fs` estimates the path to the opaque surface behind, bends the picture and mixes in the environment by
Fresnel. The tint is what is let through per metre at an opacity of one; the opacity scales the thickness. Where nothing
opaque is behind there is no path to measure, and nothing is absorbed. It works without a sky. Waves (geometry moved) and
what is under the surface (a volume's shading) are separate: a body of water is a mesh with such a material and a box
medium under it ([media.md](media.md)).

A closed mesh with `solidGlass` on is drawn by its nearest face only.

## A shader of your own

It includes `sfe.glsl`, `sfe_material.glsl` and then `sfe_transparent.glsl`, in that order, and first of all discards the side
it is not drawn by: `if (sfeOtherSide()) { discard; }`, or its surfaces are blended twice. Set 0 gives it the colour behind
the layer at binding 6 (`sceneCopy`) and the opaque depth at binding 12 (`sceneDepth`, 1 for the background); the live
depth attachment is for the depth test and writes only. It outputs premultiplied colour, with an alpha of 1 when it has
already put the background in.

## Order

Each group of one shader sorts its own instances back to front: the inner side of each by the far end of its box along the
view, the outer side by the near end. A mesh is one thing to it: panes or bottles standing apart want a mesh each, or one
that stands behind something may be drawn over it. The instances share one copy of the colour behind them, so
groups that overlap do not refract each other; a body's bend is in that copy already. An application that draws other surfaces at another point of the frame
uses the same inputs (`TransparentLayer`); each layer copies its own colour, into a shared target. A layer whose pipelines mark the depth's
stencil asks for it (`init`'s `stencil`): what is in it as the layer begins is undefined.
