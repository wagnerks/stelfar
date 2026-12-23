# Transparent materials

What lets the picture behind it through is drawn by one pass, `Transparent`, after the media and before TAA. A material
is drawn there when its `transparent` is on: as glass, or by a fragment shader of its own.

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

It includes `sfe.glsl`, `sfe_material.glsl` and then `sfe_transparent.glsl`, in that order. Set 0 gives it the colour behind
the layer at binding 6 (`sceneCopy`) and the opaque depth at binding 12 (`sceneDepth`, 1 for the background); the live
depth attachment is for the depth test and writes only. It outputs premultiplied colour, with an alpha of 1 when it has
already put the background in.

## Order

Each group of one shader sorts its own instances back to front, and they share one copy of the colour behind them, so
groups that overlap do not refract each other. An application that draws other surfaces at another point of the frame
uses the same inputs (`TransparentLayer`); each layer copies its own colour, into a shared target.
