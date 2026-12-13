"""Import an F6 capture with Blender's OBJ importer and pack its textures."""
import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

import bpy
from mathutils import Vector


def find_capture(arg):
    if arg:
        path = Path(arg).resolve()
        obj = path / "scene.obj" if path.is_dir() else path
    else:
        import winreg

        key = r"Software\Microsoft\Windows\CurrentVersion\Explorer\User Shell Folders"
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, key) as folders:
            personal, _ = winreg.QueryValueEx(folders, "Personal")
        root = Path(os.path.expandvars(personal)) / "Virtual-On OT" / "captures"
        # The game timestamps directory names and publishes them by renaming
        # a .partial folder only after all material and image files are ready.
        obj = max((f for f in root.glob("battle-*/scene.obj")
                   if not f.parent.name.endswith(".partial")),
                  key=lambda f: f.parent.name, default=None)
        if obj is None:
            raise FileNotFoundError(f"No F6 captures found in {root}")
    if not obj.is_file() or obj.suffix.lower() != ".obj":
        raise FileNotFoundError(f"Choose an exported capture folder or OBJ file: {obj}")
    return obj


def set_view(meshes):
    # Center the initial view on the middle half of the mesh centers. The sky
    # geometry in some arenas is hundreds of meters across.
    centers = []
    for obj in meshes:
        local_center = (Vector(obj.bound_box[0]) + Vector(obj.bound_box[6])) * 0.5
        centers.append(obj.matrix_world @ local_center)
    axes = [sorted(point[i] for point in centers) for i in range(3)]
    low = Vector([values[(len(values)-1)//4] for values in axes])
    high = Vector([values[(len(values)-1)*3//4] for values in axes])
    for screen in bpy.data.screens:
        for area in screen.areas:
            if area.type == 'VIEW_3D':
                view = area.spaces.active
                view.shading.color_type = 'TEXTURE'
                view.shading.type = 'MATERIAL'
                view.clip_end = max(view.clip_end, 2000)
                view.region_3d.view_location = (low + high) * 0.5
                view.region_3d.view_distance = max(5, (high-low).length * 1.4)


def prepare(obj):
    output = obj.with_name(f"{obj.stem}-textured.blend")
    if output.is_file():
        return output

    mtl = obj.with_suffix(".mtl")
    if not mtl.is_file():
        raise FileNotFoundError(f"Missing {mtl.name}. Keep the F6 capture files together.")
    maps = {}
    material = None
    for line in mtl.read_text(encoding="utf-8").splitlines():
        key, _, value = line.strip().partition(" ")
        if key == "newmtl":
            material = value
        elif key in ("map_Kd", "map_d"):
            if not (obj.parent / value).is_file():
                raise FileNotFoundError(f"Missing capture texture: {obj.parent / value}")
            maps[(material, key)] = value

    bpy.ops.wm.read_factory_settings(use_empty=True)
    bpy.ops.wm.obj_import(filepath=str(obj))
    meshes = [o for o in bpy.context.scene.objects if o.type == 'MESH']
    if not meshes:
        raise ValueError(f"No meshes imported from {obj}")
    for (name, key), filename in maps.items():
        mat = bpy.data.materials.get(name)
        # The OBJ can omit materials declared for degenerate geometry.
        if mat is None or not mat.users:
            continue
        nodes = mat.node_tree.nodes if mat.node_tree else ()
        shader = next((n for n in nodes if n.type == 'BSDF_PRINCIPLED'), None)
        socket = shader.inputs['Base Color' if key == 'map_Kd' else 'Alpha'] if shader else None
        node = socket.links[0].from_node if socket and socket.is_linked else None
        if not node or node.type != 'TEX_IMAGE' or not node.image or Path(node.image.filepath).name != filename:
            raise ValueError(f"Blender could not connect {filename} to {name}")
        if key == 'map_Kd':
            mat.node_tree.nodes.active = node
    for image in bpy.data.images:
        if image.source == 'FILE':
            image.pack()
            if not image.packed_file:
                raise IOError(f"Could not pack {image.name}")
            image.filepath = "//" + Path(image.filepath).name
    bpy.ops.object.select_all(action='DESELECT')
    set_view(meshes)

    # Both concurrent launches on Windows and a later double-click preserve
    # any edits in the previously generated project.
    with tempfile.TemporaryDirectory(dir=obj.parent) as scratch:
        temp = Path(scratch) / output.name
        bpy.ops.wm.save_as_mainfile(filepath=str(temp), compress=True, relative_remap=False)
        try:
            temp.rename(output)
        except FileExistsError:
            if not output.is_file():
                raise
    return output


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", nargs="?", help="capture folder or OBJ (default: latest capture)")
    parser.add_argument("--save-only", action="store_true", help="prepare the file without opening a window")
    args = parser.parse_args(sys.argv[sys.argv.index("--")+1:])
    blend = prepare(find_capture(args.capture))
    print(f"Textured capture: {blend}", flush=True)
    if not args.save_only:
        subprocess.Popen([bpy.app.binary_path, str(blend)], creationflags=subprocess.CREATE_NO_WINDOW)
