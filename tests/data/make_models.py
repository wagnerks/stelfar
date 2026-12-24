"""The models of the engine's tests, made here from nothing: engine/tests/data/models/{churn,walker}, under the engine's own licence.

    blender --background --factory-startup --python tests/data/make_models.py

churn: a milk churn, closed all round: an OBJ with its .mtl and maps, a Collada, an FBX, and a glTF of four parts with its
buffer and PBR maps. walker: a jointed figure on 21 bones with a walk: an FBX of three meshes, a Collada of one with a
matrix track a joint. Blender is needed for the FBX files and the pictures only; the rest is written here.
"""
import json
import math
import struct
from pathlib import Path

import bpy
import numpy as np

OUT = Path(__file__).resolve().parent / 'models'
CHURN, WALKER = OUT / 'churn', OUT / 'walker'
TAU = 2 * math.pi


class Part:
    """Triangles with a normal, a tangent and a place on the maps for each vertex; Y up, metres."""
    def __init__(self, name):
        self.name, self.p, self.n, self.t, self.uv, self.w, self.tri = name, [], [], [], [], [], []

    def sweep(self, rings, around, uv, weights=None):
        """A tube through `rings` (centre, side, up, radius, normal's lean along the tube), closed by its ends drawn to a point."""
        first, rows = len(self.p), len(rings)
        for i, (centre, side, up, radius, lean) in enumerate(rings):
            along = np.cross(side, up)
            for j in range(around + 1):
                a = TAU * j / around
                out = math.cos(a) * side + math.sin(a) * up
                normal = out * math.cos(lean) + along * math.sin(lean)
                self.p.append(centre + out * radius)
                self.n.append(normal)
                self.t.append(-math.sin(a) * side + math.cos(a) * up)
                self.uv.append((uv[0] + uv[2] * j / around, uv[1] + uv[3] * i / (rows - 1)))
                if weights:
                    self.w.append(weights[i])
        for i in range(rows - 1):
            for j in range(around):
                a, b = first + i * (around + 1) + j, first + (i + 1) * (around + 1) + j
                # The end rings are points: the triangle without a side there is left out.
                if rings[i][3] > 0:
                    self.tri.append((a, a + 1, b + 1))
                if rings[i + 1][3] > 0:
                    self.tri.append((a, b + 1, b))


def lathe(part, profile, uv, around=48):
    """`profile`, (radius, height) from the bottom to the top, turned about the vertical; a corner's normal is its two sides' mean."""
    x, z = np.array([1., 0, 0]), np.array([0, 0, -1.])
    points = np.array(profile, float)
    rings = []
    for i, (r, y) in enumerate(points):
        d = points[min(i + 1, len(points) - 1)] - points[max(i - 1, 0)]
        rings.append((np.array([0, y, 0.]), x, z, r, math.atan2(-d[0], d[1])))
    part.sweep(rings, around, uv)


def churn():
    body, lid = Part('body'), Part('lid')
    lathe(body, [(0, 0), (.15, 0), (.165, .004), (.17, .015), (.17, .05), (.176, .056), (.176, .066), (.17, .072), (.17, .16), (.17, .25),
                 (.17, .34), (.176, .346), (.176, .356), (.17, .362), (.165, .39), (.15, .42), (.125, .445), (.105, .462), (.1, .48),
                 (.1, .52), (.112, .535), (.112, .545), (.1, .55), (0, .55)], (0, 0, 1, .68))
    lathe(lid, [(0, .551), (.1, .551), (.118, .553), (.122, .56), (.122, .575), (.115, .584), (.09, .588), (.05, .598), (.03, .602),
                (.022, .612), (.022, .622), (.03, .632), (.03, .642), (.02, .65), (0, .652)], (0, .7, 1, .14))
    handles = []
    for name, sign in (('handle_left', -1), ('handle_right', 1)):
        part, rings, steps = Part(name), [], 20
        for i in range(steps + 1):
            a = math.pi * i / steps - math.pi / 2
            outward = np.array([sign * math.cos(a), math.sin(a), 0])
            centre = np.array([sign * .105, .45, 0]) + outward * np.array([.085, .055, 0])
            along = np.array([-sign * math.sin(a), math.cos(a), 0])
            up = np.array([0, 0, 1.])
            side = np.cross(up, along)
            if i == 0:
                rings.append((centre, side, up, 0, -math.pi / 2))
            rings.append((centre, side, up, .011, 0))
            if i == steps:
                rings.append((centre, side, up, 0, math.pi / 2))
        part.sweep(rings, 12, (0, .86, 1, .13))
        handles.append(part)
    return [body, lid, *handles]


# The walker's joints: name, parent, place at rest. Every joint's own axes are the world's.
JOINTS = [('hips', None, (0, .96, 0)), ('spine', 'hips', (0, 1.1, 0)), ('chest', 'spine', (0, 1.28, 0)), ('neck', 'chest', (0, 1.5, 0)),
          ('head', 'neck', (0, 1.6, 0)), ('crown', 'head', (0, 1.8, 0))]
for side, s in (('left', 1), ('right', -1)):
    JOINTS += [(f'{side}_shoulder', 'chest', (s * .19, 1.44, 0)), (f'{side}_elbow', f'{side}_shoulder', (s * .24, 1.17, 0)),
               (f'{side}_wrist', f'{side}_elbow', (s * .26, .92, .03)), (f'{side}_hip', 'hips', (s * .1, .92, 0)),
               (f'{side}_knee', f'{side}_hip', (s * .11, .5, .02)), (f'{side}_ankle', f'{side}_knee', (s * .11, .09, 0)),
               (f'{side}_toe', f'{side}_ankle', (s * .12, .05, .15))]
JOINTS += [('tail', 'hips', (0, 1.0, -.12))]
NAMES = [j[0] for j in JOINTS]
PLACE = {j[0]: np.array(j[2], float) for j in JOINTS}
FRAMES = 40  # and the first again: a walk's two steps


def limb(part, chain, radii, uv, around=16):
    """A tube along the joints of `chain`, `radii` (how far along, 0..1; radius), each vertex hung on the two joints it is between."""
    places = [PLACE[c] if isinstance(c, str) else np.array(c[1], float) for c in chain]
    names = [c if isinstance(c, str) else c[0] for c in chain]
    lengths = [0]
    for a, b in zip(places, places[1:]):
        lengths.append(lengths[-1] + np.linalg.norm(b - a))
    rings, weights = [], []
    for k, (at, radius) in enumerate(radii):
        d = at * lengths[-1]
        i = min(max(j for j, l in enumerate(lengths) if l <= d + 1e-9), len(places) - 2)
        share = (d - lengths[i]) / (lengths[i + 1] - lengths[i])
        along = (places[i + 1] - places[i]) / np.linalg.norm(places[i + 1] - places[i])
        side = np.cross((0, 0, 1.) if abs(along[2]) < .8 else (0, 1., 0), along)
        side /= np.linalg.norm(side)
        near, far = radii[max(k - 1, 0)], radii[min(k + 1, len(radii) - 1)]
        rings.append((places[i] + (places[i + 1] - places[i]) * share, side, np.cross(along, side), radius,
                      math.atan2(near[1] - far[1], (far[0] - near[0]) * lengths[-1])))
        # The first half of a bone bends with the joint before it, less and less.
        before = names[i - 1] if i and share < .3 else None
        weights.append({names[i]: .5 + share / .6, before: .5 - share / .6} if before and before != names[i] else {names[i]: 1.})
    part.sweep(rings, around, uv, weights)


def walker():
    trunk, arms, legs = Part('trunk'), Part('arms'), Part('legs')
    limb(trunk, [('hips', (0, .86, 0)), 'spine', 'chest', 'neck'], [(0, 0), (.03, .09), (.1, .135), (.2, .145), (.35, .13), (.5, .135), (.65, .155),
                 (.8, .165), (.9, .13), (.96, .07), (1, 0)], (0, 0, .5, .5), 24)
    limb(trunk, ['neck', 'head', 'crown'], [(0, 0), (.02, .055), (.25, .05), (.35, .07), (.5, .1), (.65, .11), (.8, .1), (.93, .06), (1, 0)], (0, .5, .5, .5), 24)
    for i, side in enumerate(('left', 'right')):
        hand = PLACE[f'{side}_wrist'] * (1, 1, 1) + (0, -.17, .02)
        limb(arms, [f'{side}_shoulder', f'{side}_elbow', f'{side}_wrist', ('', hand)], [(0, 0), (.02, .045), (.08, .058), (.2, .052), (.34, .045), (.39, .043),
                    (.44, .043), (.55, .042), (.7, .032), (.76, .03), (.84, .045), (.94, .035), (1, 0)], (.5 + .25 * i, 0, .25, .5))
        limb(legs, [f'{side}_hip', f'{side}_knee', f'{side}_ankle'], [(0, 0), (.02, .075), (.1, .09), (.25, .083), (.42, .064), (.5, .06), (.58, .06),
                    (.7, .058), (.9, .04), (.98, .036), (1, 0)], (.5 + .25 * i, .5, .25, .35))
        back = PLACE[f'{side}_ankle'] * (1, 0, 1) + (0, .045, -.06)
        limb(legs, [(f'{side}_ankle', back), f'{side}_toe', ('', PLACE[f'{side}_toe'] + (0, -.01, .08))], [(0, 0), (.05, .035), (.3, .045), (.6, .042), (.8, .038), (.95, .025), (1, 0)],
             (.5 + .25 * i, .85, .25, .15))
    limb(trunk, ['tail', ('', (0, .8, -.3))], [(0, 0), (.05, .03), (.5, .022), (.95, .01), (1, 0)], (.45, .95, .05, .05), 8)
    return [trunk, arms, legs]


def turn(axis, angle):
    c, s = math.cos(angle), math.sin(angle)
    m = np.eye(4)
    i, j = {'x': (1, 2), 'y': (2, 0), 'z': (0, 1)}[axis]
    m[i, i], m[i, j], m[j, i], m[j, j] = c, -s, s, c
    return m


def pose(frame):
    """Each joint's turn about its own place at `frame` of the walk, and how far the hips are lifted."""
    a = TAU * frame / FRAMES
    out = {n: np.eye(4) for n in NAMES}
    out['hips'], out['chest'] = turn('y', .12 * math.sin(a)), turn('y', -.24 * math.sin(a))
    out['spine'], out['head'] = turn('z', .04 * math.cos(a)), turn('y', .12 * math.sin(a))
    out['tail'] = turn('y', .5 * math.sin(2 * a))
    for side, s in (('left', 1), ('right', -1)):
        out[f'{side}_shoulder'] = turn('x', .55 * s * math.sin(a)) @ turn('z', .08 * s)
        out[f'{side}_elbow'] = turn('x', -.45 - .25 * s * math.sin(a + math.pi))
        out[f'{side}_hip'] = turn('x', -.5 * s * math.sin(a))
        out[f'{side}_knee'] = turn('x', .25 + .55 * max(0, s * math.cos(a)))
        out[f'{side}_ankle'] = turn('x', -.15 + .2 * s * math.sin(a))
    return out, .02 * math.cos(2 * a)


def local(name, frame):
    parent = JOINTS[NAMES.index(name)][1]
    m = np.eye(4)
    m[:3, 3] = PLACE[name] - (PLACE[parent] if parent else 0)
    if frame is None:
        return m
    turns, lift = pose(frame)
    m[1, 3] += lift if name == 'hips' else 0
    return m @ turns[name]


# --- pictures -------------------------------------------------------------------------------------------------------------

def picture(path, rgb):
    """`rgb`, rows from the top, 0..1, as a PNG or a JPEG by the name."""
    h, w = rgb.shape[:2]
    image = bpy.data.images.new(path.stem, w, h)
    image.colorspace_settings.name = 'Non-Color'
    image.pixels.foreach_set(np.dstack([rgb[::-1], np.ones((h, w))]).astype(np.float32).ravel())
    image.file_format = 'JPEG' if path.suffix == '.jpeg' else 'PNG'
    path.parent.mkdir(parents=True, exist_ok=True)
    image.save(filepath=str(path))
    bpy.data.images.remove(image)


def waves(size):
    """Unevenness that meets itself at the edges, 0..1, and its slopes."""
    y, x = np.mgrid[0:size, 0:size] / size * TAU
    h = sum(np.sin(a * x + b * y + c) / (abs(a) + abs(b)) for a, b, c in ((3, 2, 0), (-5, 7, 1), (11, 4, 2), (-13, 17, 3), (23, -9, 4), (8, 21, 5)))
    h = (h - h.min()) / (h.max() - h.min())
    return h, np.gradient(h, axis=1), np.gradient(h, axis=0)


def mixed(share, one, other):
    return share[..., None] * np.array(one) + (1 - share[..., None]) * np.array(other)


def normals(dx, dy, strength):
    n = np.dstack([-dx * strength, dy * strength, np.ones_like(dx)])
    return n / np.linalg.norm(n, axis=2, keepdims=True) * .5 + .5


def pictures():
    h, dx, dy = waves(256)
    v = 1 - np.mgrid[0:256, 0:256][0] / 256
    band = ((v > .3) & (v < .42)).astype(float)
    colour = mixed(band, (.78, .2, .12), (.86, .85, .78)) * (.8 + .2 * h[..., None])
    worn = (h > .82).astype(float)
    colour = mixed(worn, (.45, .45, .47), (0, 0, 0)) + colour * (1 - worn[..., None])
    pbr = np.dstack([.75 + .25 * h, .3 + .45 * h, worn])
    for folder, ending in ((CHURN / 'textures', 'jpeg'), (CHURN, 'png')):
        picture(folder / f'churn_colour.{ending}', colour)
    picture(CHURN / 'textures' / 'churn_occlusion_roughness_metal.png', pbr)
    for folder in (CHURN / 'textures', CHURN):
        picture(folder / 'churn_normal.png', normals(dx, dy, 6))
    picture(CHURN / 'churn_shine.png', np.dstack([1 - pbr[..., 1]] * 3))
    u = np.mgrid[0:256, 0:256][1] / 256
    checks = ((np.floor(u * 16) + np.floor(v * 16)) % 2)
    picture(WALKER / 'textures' / 'walker_colour.png', mixed(checks, (.2, .45, .62), (.88, .72, .4)) * (.85 + .15 * h[..., None]))
    picture(WALKER / 'textures' / 'walker_normal.png', normals(dx, dy, 4))
    picture(WALKER / 'textures' / 'walker_shine.png', np.dstack([.2 + .3 * h] * 3))
    glow = ((u < .5) & (v > .68) & (v < .72)).astype(float)
    picture(WALKER / 'textures' / 'walker_glow.png', mixed(glow, (.3, .9, 1), (0, 0, 0)))


# --- files ----------------------------------------------------------------------------------------------------------------

def text(path, lines):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text('\n'.join(lines) + '\n', encoding='utf-8', newline='\n')


def obj(parts):
    lines, base = ['mtllib churn.mtl'], 1
    for part in parts:
        lines += [f'o {part.name}', *('v %.6f %.6f %.6f' % tuple(p) for p in part.p), *('vt %.6f %.6f' % uv for uv in part.uv),
                  *('vn %.5f %.5f %.5f' % tuple(n) for n in part.n), 'usemtl churn', 's 1',
                  *('f ' + ' '.join(f'{i + base}/{i + base}/{i + base}' for i in t) for t in part.tri)]
        base += len(part.p)
    text(CHURN / 'churn.obj', lines)
    text(CHURN / 'churn.mtl', ['newmtl churn', 'Ns 225', 'Ka 1 1 1', 'Kd 0.8 0.8 0.8', 'Ks 0.5 0.5 0.5', 'Ke 0 0 0', 'Ni 1.45', 'd 1', 'illum 2',
                               'map_Kd churn_colour.png', 'map_Ks churn_shine.png', 'map_Bump churn_normal.png'])


def gltf(parts):
    data, views, accessors, meshes, nodes = b'', [], [], [], [{'name': 'churn', 'children': [1]}, {'name': 'turned', 'rotation': [0, math.sin(.3), 0, math.cos(.3)], 'children': []}]

    def put(values, fmt, kind, target):
        nonlocal data
        a = np.array(values, dtype='<f4' if fmt == 5126 else '<u2')
        views.append({'buffer': 0, 'byteOffset': len(data), 'byteLength': a.nbytes, 'target': target})
        data += a.tobytes() + b'\0' * (-a.nbytes % 4)
        flat = a.reshape(len(a), -1)
        accessors.append({'bufferView': len(views) - 1, 'componentType': fmt, 'count': len(a), 'type': kind, 'min': flat.min(0).tolist(), 'max': flat.max(0).tolist()})
        return len(accessors) - 1

    for part in parts:
        # Each part about its own middle, put in its place by its node.
        p = np.array(part.p)
        middle = (p.min(0) + p.max(0)) / 2
        at = {'POSITION': put(p - middle, 5126, 'VEC3', 34962), 'NORMAL': put(part.n, 5126, 'VEC3', 34962),
              'TANGENT': put([(*t, 1) for t in part.t], 5126, 'VEC4', 34962), 'TEXCOORD_0': put([(u, 1 - v) for u, v in part.uv], 5126, 'VEC2', 34962)}
        meshes.append({'name': part.name, 'primitives': [{'attributes': at, 'indices': put(np.array(part.tri).ravel(), 5123, 'SCALAR', 34963), 'material': 0, 'mode': 4}]})
        nodes[1]['children'].append(len(nodes))
        nodes.append({'name': part.name, 'mesh': len(meshes) - 1, 'translation': middle.tolist()})
    (CHURN / 'churn.bin').write_bytes(data)
    names = ['churn_colour.jpeg', 'churn_occlusion_roughness_metal.png', 'churn_normal.png']
    text(CHURN / 'churn.gltf', [json.dumps({
        'asset': {'version': '2.0', 'generator': 'engine/tests/data/make_models.py'}, 'scene': 0, 'scenes': [{'nodes': [0]}], 'nodes': nodes, 'meshes': meshes,
        'materials': [{'name': 'churn', 'doubleSided': True, 'normalTexture': {'index': 2}, 'occlusionTexture': {'index': 1},
                       'pbrMetallicRoughness': {'baseColorTexture': {'index': 0}, 'metallicRoughnessTexture': {'index': 1}}}],
        'textures': [{'sampler': 0, 'source': i} for i in range(3)], 'images': [{'uri': 'textures/' + n} for n in names],
        'samplers': [{'magFilter': 9729, 'minFilter': 9987, 'wrapS': 10497, 'wrapT': 10497}],
        'accessors': accessors, 'bufferViews': views, 'buffers': [{'uri': 'churn.bin', 'byteLength': len(data)}]}, indent=1)])


def numbers(values):
    return ' '.join('%.6g' % x for x in np.array(values, float).ravel())


def source(at, values, params, kind='float'):
    """A Collada source: `params`, the names of what each value is made of."""
    stride = 16 if params == ['TRANSFORM'] else len(params)
    flat = values if kind != 'float' else np.array(values, float).ravel()
    tag = 'float_array' if kind == 'float' else 'Name_array'
    inside = numbers(flat) if kind == 'float' else ' '.join(flat)
    of = 'float4x4' if stride == 16 else kind
    return (f'<source id="{at}"><{tag} id="{at}-array" count="{len(flat)}">{inside}</{tag}><technique_common><accessor source="#{at}-array" '
            f'count="{len(flat) // stride}" stride="{stride}">' + ''.join(f'<param name="{p}" type="{of}"/>' for p in params) + '</accessor></technique_common></source>')


def collada(path, parts, maps, skinned):
    images, params, uses = [], [], {}
    for slot, file in maps.items():
        images.append(f'<image id="{slot}-image" name="{slot}"><init_from>{file}</init_from></image>')
        params.append(f'<newparam sid="{slot}-surface"><surface type="2D"><init_from>{slot}-image</init_from></surface></newparam>'
                      f'<newparam sid="{slot}-sampler"><sampler2D><source>{slot}-surface</source></sampler2D></newparam>')
        uses[slot] = f'<texture texture="{slot}-sampler" texcoord="CHANNEL0"/>'
    colour = '<color>%s</color>'
    bump = f'<extra><technique profile="FCOLLADA"><bump>{uses["bump"]}</bump></technique></extra>' if 'bump' in uses else ''
    material = (f'<phong><emission>{uses.get("emission", colour % "0 0 0 1")}</emission><diffuse>{uses.get("diffuse", colour % "0.8 0.8 0.8 1")}</diffuse>'
                f'<specular>{uses.get("specular", colour % "0.5 0.5 0.5 1")}</specular><shininess><float>20</float></shininess></phong>')
    geometries, controllers, nodes, animations = [], [], [], []
    bind = '<bind_material><technique_common><instance_material symbol="skin" target="#skin"><bind_vertex_input semantic="CHANNEL0" input_semantic="TEXCOORD" input_set="0"/></instance_material></technique_common></bind_material>'
    for part in parts:
        n = part.name
        geometries.append(f'<geometry id="{n}" name="{n}"><mesh>' + source(f'{n}-places', part.p, 'XYZ') + source(f'{n}-normals', part.n, 'XYZ') + source(f'{n}-uv', part.uv, 'ST')
                          + f'<vertices id="{n}-vertices"><input semantic="POSITION" source="#{n}-places"/></vertices><triangles material="skin" count="{len(part.tri)}">'
                          f'<input semantic="VERTEX" source="#{n}-vertices" offset="0"/><input semantic="NORMAL" source="#{n}-normals" offset="1"/><input semantic="TEXCOORD" source="#{n}-uv" offset="2" set="0"/>'
                          '<p>' + ' '.join(f'{i} {i} {i}' for t in part.tri for i in t) + '</p></triangles></mesh></geometry>')
        if not skinned:
            nodes.append(f'<node id="{n}-node" name="{n}"><instance_geometry url="#{n}">{bind}</instance_geometry></node>')
            continue
        shares, pairs = [], []
        for w in part.w:
            pairs.append([(NAMES.index(j), len(shares) + k) for k, j in enumerate(w)])
            shares += w.values()
        inverse = []
        for j in NAMES:
            m = np.eye(4)
            m[:3, 3] = -PLACE[j]
            inverse.append(m)
        controllers.append(f'<controller id="{n}-skin"><skin source="#{n}"><bind_shape_matrix>{numbers(np.eye(4))}</bind_shape_matrix>' + source(f'{n}-joints', NAMES, ['JOINT'], 'name')
                           + source(f'{n}-inverse', inverse, ['TRANSFORM']) + source(f'{n}-shares', shares, ['WEIGHT'])
                           + f'<joints><input semantic="JOINT" source="#{n}-joints"/><input semantic="INV_BIND_MATRIX" source="#{n}-inverse"/></joints><vertex_weights count="{len(pairs)}">'
                           f'<input semantic="JOINT" source="#{n}-joints" offset="0"/><input semantic="WEIGHT" source="#{n}-shares" offset="1"/>'
                           f'<vcount>{" ".join(str(len(p)) for p in pairs)}</vcount><v>{" ".join(f"{a} {b}" for p in pairs for a, b in p)}</v></vertex_weights></skin></controller>')
        nodes.append(f'<node id="{n}-node" name="{n}"><instance_controller url="#{n}-skin"><skeleton>#hips</skeleton>{bind}</instance_controller></node>')
    if skinned:
        def joint(name):
            return (f'<node id="{name}" name="{name}" sid="{name}" type="JOINT"><matrix sid="matrix">{numbers(local(name, None))}</matrix>'
                    + ''.join(joint(j[0]) for j in JOINTS if j[1] == name) + '</node>')
        nodes.insert(0, joint('hips'))
        for name in NAMES:
            animations.append(f'<animation id="{name}-anim" name="{name}">' + source(f'{name}-times', [f / 30 for f in range(FRAMES + 1)], ['TIME'])
                              + source(f'{name}-moves', [local(name, f) for f in range(FRAMES + 1)], ['TRANSFORM']) + source(f'{name}-ways', ['LINEAR'] * (FRAMES + 1), ['INTERPOLATION'], 'name')
                              + f'<sampler id="{name}-sampler"><input semantic="INPUT" source="#{name}-times"/><input semantic="OUTPUT" source="#{name}-moves"/>'
                              f'<input semantic="INTERPOLATION" source="#{name}-ways"/></sampler><channel source="#{name}-sampler" target="{name}/matrix"/></animation>')
    library = lambda name, items: [f'<library_{name}>', *items, f'</library_{name}>'] if items else []
    text(path, ['<?xml version="1.0" encoding="utf-8"?>', '<COLLADA xmlns="http://www.collada.org/2005/11/COLLADASchema" version="1.4.1">',
                '<asset><contributor><authoring_tool>engine/tests/data/make_models.py</authoring_tool></contributor><created>2026-12-25T00:00:00Z</created>'
                '<modified>2026-12-25T00:00:00Z</modified><unit name="meter" meter="1"/><up_axis>Y_UP</up_axis></asset>', *library('images', images),
                *library('materials', ['<material id="skin" name="skin"><instance_effect url="#skin-fx"/></material>']),
                *library('effects', [f'<effect id="skin-fx"><profile_COMMON>{"".join(params)}<technique sid="standard">{material}{bump}</technique></profile_COMMON></effect>']),
                *library('geometries', geometries), *library('controllers', controllers), *library('animations', animations),
                *library('visual_scenes', ['<visual_scene id="scene" name="scene">', *nodes, '</visual_scene>']), '<scene><instance_visual_scene url="#scene"/></scene>', '</COLLADA>'])


def upright(v):
    return (v[0], -v[2], v[1])  # Blender's Z up


def fbx(path, parts, maps, skinned):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    material = bpy.data.materials.new(path.stem)
    material.use_nodes = True
    tree = material.node_tree
    shader = next(n for n in tree.nodes if n.type == 'BSDF_PRINCIPLED')
    for slot, file in maps.items():
        image = bpy.data.images.new(Path(file).name, 4, 4)
        image.source, image.filepath = 'FILE', str(path.parent / file)
        node = tree.nodes.new('ShaderNodeTexImage')
        node.image = image
        if slot == 'normal':
            image.colorspace_settings.name = 'Non-Color'
            turned = tree.nodes.new('ShaderNodeNormalMap')
            tree.links.new(node.outputs['Color'], turned.inputs['Color'])
            tree.links.new(turned.outputs['Normal'], shader.inputs['Normal'])
        else:
            tree.links.new(node.outputs['Color'], shader.inputs['Base Color'])
    scene = bpy.context.scene
    rig = None
    if skinned:
        rig = bpy.data.objects.new('skeleton', bpy.data.armatures.new('skeleton'))
        scene.collection.objects.link(rig)
        bpy.context.view_layer.objects.active = rig
        bpy.ops.object.mode_set(mode='EDIT')
        for name, parent, _ in JOINTS:
            bone = rig.data.edit_bones.new(name)
            bone.head = upright(PLACE[name])
            bone.tail = upright(PLACE[name] + (0, .08, 0))
            bone.parent = rig.data.edit_bones[parent] if parent else None
        bpy.ops.object.mode_set(mode='POSE')
        # A bone at rest has its own axes: the walk's turns, about the world's, are brought to them.
        world = np.array([[1, 0, 0, 0], [0, 0, -1, 0], [0, 1, 0, 0], [0, 0, 0, 1.]])
        from mathutils import Matrix
        scene.render.fps, scene.frame_start, scene.frame_end = 30, 0, FRAMES
        for frame in range(0, FRAMES + 1, 2):
            turns, lift = pose(frame)
            for name in NAMES:
                bone = rig.pose.bones[name]
                rest = bone.bone.matrix_local.to_3x3()
                turned = Matrix((world @ turns[name] @ world.T)[:3, :3].tolist())
                bone.rotation_quaternion = (rest.inverted() @ turned @ rest).to_quaternion()
                bone.keyframe_insert('rotation_quaternion', frame=frame)
                if name == 'hips':
                    bone.location = rest.inverted() @ Matrix.Translation((0, 0, lift)).to_translation()
                    bone.keyframe_insert('location', frame=frame)
        bpy.ops.object.mode_set(mode='OBJECT')
    for part in parts:
        mesh = bpy.data.meshes.new(part.name)
        mesh.from_pydata([upright(p) for p in part.p], [], part.tri)
        mesh.materials.append(material)
        layer = mesh.uv_layers.new(name='map')
        for loop in mesh.loops:
            layer.data[loop.index].uv = part.uv[loop.vertex_index]
        mesh.polygons.foreach_set('use_smooth', [True] * len(mesh.polygons))
        mesh.normals_split_custom_set_from_vertices([upright(n) for n in part.n])
        thing = bpy.data.objects.new(part.name, mesh)
        scene.collection.objects.link(thing)
        if skinned:
            thing.parent = rig
            thing.modifiers.new('skeleton', 'ARMATURE').object = rig
            for v, w in enumerate(part.w):
                for name, share in w.items():
                    group = thing.vertex_groups.get(name) or thing.vertex_groups.new(name=name)
                    group.add([v], share, 'REPLACE')
    bpy.ops.export_scene.fbx(filepath=str(path), object_types={'ARMATURE', 'MESH'}, add_leaf_bones=False, mesh_smooth_type='FACE', path_mode='RELATIVE',
                             bake_anim=skinned, bake_anim_use_all_actions=False, bake_anim_use_nla_strips=False)
    # No path of the machine it was made on: the folder before a picture's name gives way to as many characters of ./
    here, data = (str(path.parent) + '\\').encode(), path.read_bytes()
    path.write_bytes(data.replace(here, (b'./' * len(here))[:len(here) - len(here) % 2] + b'/' * (len(here) % 2)))


def whole(name, parts):
    """`parts` as one mesh."""
    one = Part(name)
    for part in parts:
        base = len(one.p)
        one.p += part.p; one.n += part.n; one.t += part.t; one.uv += part.uv; one.w += part.w
        one.tri += [tuple(i + base for i in t) for t in part.tri]
    return one


CHURN.mkdir(parents=True, exist_ok=True)
WALKER.mkdir(parents=True, exist_ok=True)
pictures()
churned, walked = churn(), walker()
obj(churned)
gltf(churned)
collada(CHURN / 'churn.dae', churned, {}, False)
collada(WALKER / 'walker.dae', [whole('walker', walked)], {'diffuse': 'textures/walker_colour.png', 'emission': 'textures/walker_glow.png',
                                                           'specular': 'textures/walker_shine.png', 'bump': 'textures/walker_normal.png'}, True)
fbx(CHURN / 'churn.fbx', churned, {'colour': 'churn_colour.png', 'normal': 'churn_normal.png'}, False)
fbx(WALKER / 'walker.fbx', walked, {'colour': 'textures/walker_colour.png', 'normal': 'textures/walker_normal.png'}, True)
print('made:', *(f'{part.name} {len(part.tri)}' for part in churned + walked), 'triangles;', len(JOINTS), 'joints')
