import hashlib
import struct
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path
from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from tools.c47_phase1 import (
    Chunk,
    FormatError,
    _write_obj,
    _skin_mesh,
    decode_ima_adpcm,
    parse_chunk,
    parse_pathfinder,
    parse_texture,
    parse_wave,
    reconstruct_pack,
    texture_dxt_rgba,
    texture_rgba,
)
from tools.c47conv import (
    FRONTEND_STATE_IDS,
    MODEL_BATCH,
    MODEL_HEADER,
    MODEL_VERTEX,
    SCENE_CELL,
    SCENE_HEADER,
    SCENE_OBJECT,
    _mission_texture_sources,
    _frontend_archives,
    _frontend_state,
    _mesh_binary,
    _runtime_matrix,
    _runtime_position,
    _write_scene,
    _texture_dimensions,
    _texture_asset_digest,
    _texture_encoding,
    _texture_mipmap_levels,
    _texture_vram_bytes,
    _pad_texture_aspect,
)
from tools.c47_anm import parse_animation_metadata


def pack_chunk(tag, data=b""):
    return tag.encode("ascii")[::-1] + struct.pack("<I", len(data) + 8) + data


def pack_repeat_single_data(tag, repeat_bytes, data_offset, payload_offset=0, patch=0):
    virtual_size = data_offset + len(repeat_bytes)
    virtual_chunk = (
        tag.encode("ascii")[::-1]
        + struct.pack("<II", virtual_size | 0x40000000, data_offset)
        + struct.pack("<II", 1, len(repeat_bytes))
    )
    tree = virtual_chunk
    record = struct.pack("<IIII", payload_offset, data_offset, len(repeat_bytes), patch)
    header = struct.pack("<II", 0, len(virtual_chunk))
    return header + tree + record


def make_texture(tag, payload, width=4, height=4):
    data = (
        struct.pack("<IHHIII", 7, height, width, 1, 0, 0)
        + b"test\0"
        + struct.pack("<I", len(payload))
        + payload
    )
    return parse_texture(Chunk(int.from_bytes(tag.encode("ascii"), "big"), len(data), data))


class FrontendConversionTests(unittest.TestCase):
    def test_discovers_only_frontend_and_convertible_cutscene_archives(self):
        with tempfile.TemporaryDirectory() as temporary_directory:
            game_root = Path(temporary_directory)
            (game_root / "Intro.zip").touch()
            (game_root / "OptionsScreen.zip").touch()
            cutscenes = game_root / "Cutscenes"
            scene_archive = cutscenes / "Intro" / "Intro.zip"
            common_archive = cutscenes / "FlashBacks" / "FlashBacks.zip"
            scene_archive.parent.mkdir(parents=True)
            common_archive.parent.mkdir(parents=True)
            with zipfile.ZipFile(scene_archive, "w") as archive:
                archive.writestr("Pack.SPK", b"scene")
            with zipfile.ZipFile(common_archive, "w") as archive:
                archive.writestr("shared.bin", b"common assets")

            archives = _frontend_archives(game_root)

        self.assertEqual(
            [name for name, _ in archives],
            ["Frontend_Main", "Frontend_Options", "Cutscene_Intro_Intro"],
        )

    def test_frontend_state_is_taken_from_scene_path(self):
        self.assertEqual(FRONTEND_STATE_IDS["StateMain"], 1)
        self.assertEqual(_frontend_state({"path": ("Intro", "StateDisplay")}), 11)
        self.assertEqual(_frontend_state({"path": ("Cutscene", "Scene")}), 0)

    def test_frontend_state_is_written_into_scene_flags(self):
        identity = (
            (1.0, 0.0, 0.0, 0.0),
            (0.0, 1.0, 0.0, 0.0),
            (0.0, 0.0, 1.0, 0.0),
            (0.0, 0.0, 0.0, 1.0),
        )
        scene = {
            "objects": [
                {
                    "type": 1,
                    "flags": 0,
                    "path": ("StateMain", "Logo"),
                    "matrix": identity,
                    "mesh": None,
                }
            ]
        }
        with tempfile.TemporaryDirectory() as temporary_directory:
            path = Path(temporary_directory) / "frontend.c47s"
            _write_scene(path, scene, {}, [], frontend=True)
            data = path.read_bytes()

        header = SCENE_HEADER.unpack_from(data)
        object_row = SCENE_OBJECT.unpack_from(data, header[9])
        self.assertEqual(object_row[6], FRONTEND_STATE_IDS["StateMain"] << 1)


class ChunkReaderTests(unittest.TestCase):
    def test_reads_plain_chunk(self):
        chunk = parse_chunk(pack_chunk("DATA", b"hello"))
        self.assertEqual(chunk.name, "DATA")
        self.assertEqual(chunk.main_data, b"hello")

    def test_rejects_chunk_past_end_of_buffer(self):
        with self.assertRaisesRegex(FormatError, "exceeds available data"):
            parse_chunk(b"DATA" + struct.pack("<I", 100))

    def test_reconstructs_pack_repeat_payload_and_patch_word(self):
        repeat = b"\x00\x00\x00\x00payload"
        packed = pack_repeat_single_data("TEST", repeat, 20, patch=0x12345678)
        chunk = reconstruct_pack(packed, repeat)
        self.assertEqual(chunk.name, "TEST")
        self.assertEqual(chunk.multi_data, [struct.pack("<I", 0x12345678) + b"payload"])

    def test_applies_static_bone_weights_and_vertex_remaps(self):
        bone_transform = struct.pack(
            "<12d",
            10.0, 0.0, 0.0,
            0.0, 0.0, 1.0,
            0.0, 1.0, 0.0,
            1.0, 0.0, 0.0,
        )
        bone_info = struct.pack("<HH7d16s", 0xFFFF, 0, *([0.0] * 7), b"root")
        extension = Chunk(
            int.from_bytes(b"HEAD", "big"),
            0,
            children=[
                Chunk(int.from_bytes(b"LCHE", "big"), 0, struct.pack("<4I", 1, 0, 0, 2)),
                Chunk(int.from_bytes(b"HMTX", "big"), 0, multi_data=[bone_transform]),
                Chunk(int.from_bytes(b"HPRE", "big"), 0, bone_info),
                Chunk(int.from_bytes(b"HPTS", "big"), 0, struct.pack("<H", 2)),
                Chunk(
                    int.from_bytes(b"HPVD", "big"),
                    0,
                    struct.pack("<IfIf", 0, 0.25, 0xC0000001, 0.75),
                ),
                Chunk(int.from_bytes(b"VRMP", "big"), 0, struct.pack("<III", 1, 3, 0)),
            ],
        )
        mesh = {
            "key": (1, 2, 3),
            "vertices": [(0.0, 0.0, 0.0), (2.0, 0.0, 0.0)],
        }

        skinned = _skin_mesh(mesh, extension)

        self.assertIsNotNone(skinned)
        self.assertEqual(skinned["vertices"], [(11.5, 0.0, 0.0)] * 2)
        self.assertTrue(skinned["skinning_applied"])

    def test_composes_parent_and_child_bone_transforms(self):
        def translated_bone(x):
            return struct.pack(
                "<12d",
                x, 0.0, 0.0,
                0.0, 0.0, 1.0,
                0.0, 1.0, 0.0,
                1.0, 0.0, 0.0,
            )

        extension = Chunk(
            int.from_bytes(b"HEAD", "big"),
            0,
            children=[
                Chunk(int.from_bytes(b"LCHE", "big"), 0, struct.pack("<4I", 2, 0, 0, 2)),
                Chunk(
                    int.from_bytes(b"HMTX", "big"),
                    0,
                    multi_data=[translated_bone(10.0), translated_bone(2.0)],
                ),
                Chunk(
                    int.from_bytes(b"HPRE", "big"),
                    0,
                    struct.pack(
                        "<HH7d16sHH7d16s",
                        0xFFFF, 0, *([0.0] * 7), b"root",
                        0, 0, *([0.0] * 7), b"child",
                    ),
                ),
                Chunk(int.from_bytes(b"HPTS", "big"), 0, struct.pack("<2H", 1, 2)),
                Chunk(
                    int.from_bytes(b"HPVD", "big"),
                    0,
                    struct.pack(
                        "<IfIfIfIf",
                        0, 1.0, 0x80000000, 0.0,
                        1, 1.0, 0xC0000001, 0.0,
                    ),
                ),
                Chunk(int.from_bytes(b"VRMP", "big"), 0, struct.pack("<I", 0)),
            ],
        )
        mesh = {"vertices": [(0.0, 0.0, 0.0), (0.0, 0.0, 0.0)]}

        skinned = _skin_mesh(mesh, extension)

        self.assertIsNotNone(skinned)
        self.assertEqual(skinned["vertices"], [(10.0, 0.0, 0.0), (12.0, 0.0, 0.0)])

    def test_rejects_incomplete_skinning_extension(self):
        extension = Chunk(
            int.from_bytes(b"HEAD", "big"),
            0,
            children=[
                Chunk(int.from_bytes(b"LCHE", "big"), 0, struct.pack("<I", 1)),
            ],
        )
        with self.assertRaisesRegex(FormatError, "missing a required bone chunk"):
            _skin_mesh({"vertices": [(0.0, 0.0, 0.0)]}, extension)

    def test_decodes_indexed_texture_pixels_with_rgba_palette(self):
        texture = {
            "format": "PALN",
            "mips": [bytes((1, 0, 1))],
            "palette": bytes((255, 0, 0, 255, 0, 128, 255, 64)),
        }
        self.assertEqual(
            texture_rgba(texture),
            bytes((0, 128, 255, 64, 255, 0, 0, 255, 0, 128, 255, 64)),
        )

    def test_decodes_dxt1_opaque_color_block(self):
        block = struct.pack("<HHI", 0xF800, 0, 0)
        self.assertEqual(
            texture_dxt_rgba(make_texture("DXT1", block)),
            bytes((255, 0, 0, 255)) * 16,
        )

    def test_decodes_dxt1_transparent_index(self):
        block = struct.pack("<HHI", 0, 0xF800, 0xFFFFFFFF)
        self.assertEqual(
            texture_dxt_rgba(make_texture("DXT1", block, width=3, height=2)),
            bytes((0, 0, 0, 0)) * 6,
        )

    def test_decodes_dxt3_explicit_alpha(self):
        block = b"\xFF" * 8 + struct.pack("<HHI", 0xF800, 0, 0)
        self.assertEqual(
            texture_dxt_rgba(make_texture("DXT3", block)),
            bytes((255, 0, 0, 255)) * 16,
        )

    def test_parses_empty_pathfinder_structure(self):
        data = (
            struct.pack("<II", 0x12312312, 1)
            + b"\0"
            + struct.pack("<IIII", 0, 0, 0, 123)
        )
        result = parse_pathfinder(data)
        self.assertEqual(result["room_count"], 0)
        self.assertEqual(result["room_instances"], 0)
        self.assertEqual(result["door_instances"], 0)
        self.assertEqual(result["last_value"], 123)

    def test_parses_ima_adpcm_wave_header(self):
        fmt = struct.pack("<HHIIHHHH", 0x0011, 1, 22050, 11100, 512, 4, 2, 1017)
        chunks = (
            b"fmt " + struct.pack("<I", len(fmt)) + fmt
            + b"fact" + struct.pack("<II", 4, 1017)
            + b"data" + struct.pack("<I", 512) + bytes(512)
        )
        wave = b"RIFF" + struct.pack("<I", len(chunks) + 4) + b"WAVE" + chunks
        result = parse_wave(wave)
        self.assertEqual(result["format_tag"], 0x0011)
        self.assertEqual(result["sample_rate"], 22050)
        self.assertEqual(result["samples_per_block"], 1017)
        self.assertEqual(result["sample_count"], 1017)
        self.assertEqual(result["data_bytes"], 512)

    def test_decodes_mono_ima_adpcm_block(self):
        fmt = struct.pack("<HHIIHHHH", 0x0011, 1, 8000, 7111, 8, 4, 2, 9)
        chunks = (
            b"fmt " + struct.pack("<I", len(fmt)) + fmt
            + b"fact" + struct.pack("<II", 4, 9)
            + b"data" + struct.pack("<I", 8) + struct.pack("<hBB", 1000, 0, 0)
            + bytes((0x17, 0x26, 0x35, 0x44))
        )
        wave = b"RIFF" + struct.pack("<I", len(chunks) + 4) + b"WAVE" + chunks
        self.assertEqual(
            decode_ima_adpcm(wave),
            struct.pack("<9h", 1000, 1013, 1019, 1041, 1056, 1087, 1116, 1150, 1191),
        )

    def test_rejects_ima_adpcm_invalid_step_index(self):
        fmt = struct.pack("<HHIIHHHH", 0x0011, 1, 8000, 8000, 8, 4, 2, 9)
        chunks = (
            b"fmt " + struct.pack("<I", len(fmt)) + fmt
            + b"fact" + struct.pack("<II", 4, 9)
            + b"data" + struct.pack("<I", 8) + struct.pack("<hBB", 1000, 89, 0) + b"\0" * 4
        )
        wave = b"RIFF" + struct.pack("<I", len(chunks) + 4) + b"WAVE" + chunks
        with self.assertRaisesRegex(FormatError, "invalid step index"):
            decode_ima_adpcm(wave)

    def test_obj_uses_correct_vertex_offsets_between_objects(self):
        identity = (
            (1.0, 0.0, 0.0, 0.0),
            (0.0, 1.0, 0.0, 0.0),
            (0.0, 0.0, 1.0, 0.0),
            (0.0, 0.0, 0.0, 1.0),
        )
        mesh = {
            "vertices": [(0.0, 0.0, 0.0), (1.0, 0.0, 0.0), (0.0, 1.0, 0.0)],
            "triangles": [0, 2, 4],
            "quads": [],
            "ftx_faces": [],
            "uv_data": [],
            "invalid_uv_values": 0,
        }
        scene = {
            "objects": [
                {"name": "first", "path": ("first",), "matrix": identity, "mesh": mesh},
                {"name": "second", "path": ("second",), "matrix": identity, "mesh": mesh},
            ],
            "meshes": [mesh],
            "textures": {},
            "light_textures": {},
        }
        with tempfile.TemporaryDirectory() as temporary_directory:
            output = Path(temporary_directory)
            _write_obj(scene, output)
            obj_lines = (output / "C1_1.obj").read_text(encoding="utf-8").splitlines()
            faces = [line for line in obj_lines if line.startswith("f ")]

        self.assertEqual(faces, ["f 1 2 3", "f 4 5 6"])

    def test_obj_keeps_triangle_and_quad_materials_in_source_order(self):
        identity = (
            (1.0, 0.0, 0.0, 0.0),
            (0.0, 1.0, 0.0, 0.0),
            (0.0, 0.0, 1.0, 0.0),
            (0.0, 0.0, 0.0, 1.0),
        )
        rgba = bytes((255, 255, 255, 255))
        mesh = {
            "vertices": [
                (0.0, 0.0, 0.0),
                (1.0, 0.0, 0.0),
                (1.0, 1.0, 0.0),
                (0.0, 1.0, 0.0),
            ],
            "triangles": [0, 2, 4],
            "quads": [0, 2, 4, 6],
            "ftx_faces": [
                (0x0020, 0, 10, 0, 0, 0),
                (0x0020, 0, 20, 0, 0, 0),
            ],
            "uv_data": [
                0.0, 0.0,
                1.0, 0.0,
                1.0, 1.0,
                9.0, 9.0,
                0.1, 0.2,
                0.3, 0.4,
                0.5, 0.6,
                0.7, 0.8,
            ],
            "invalid_uv_values": 0,
        }
        scene = {
            "objects": [
                {
                    "name": "mixed",
                    "path": ("mixed",),
                    "matrix": identity,
                    "mesh": mesh,
                }
            ],
            "meshes": [mesh],
            "textures": {
                texture_id: {
                    "width": 1,
                    "height": 1,
                    "format": "RGBA",
                    "mips": [rgba],
                }
                for texture_id in (10, 20)
            },
            "light_textures": {},
        }
        with tempfile.TemporaryDirectory() as temporary_directory:
            output = Path(temporary_directory)
            _write_obj(scene, output)
            lines = (output / "C1_1.obj").read_text(encoding="utf-8").splitlines()

        materials = [line for line in lines if line.startswith("usemtl ")]
        faces = [line for line in lines if line.startswith("f ")]
        self.assertEqual(
            materials,
            ["usemtl texture_10", "usemtl texture_20"],
        )
        self.assertEqual(
            faces,
            [
                "f 1/1 2/2 3/3",
                "f 1/4 2/5 3/6",
                "f 1/4 3/6 4/7",
            ],
        )


class AnimationMetadataTests(unittest.TestCase):
    def test_reads_c47_animation_metadata_records(self):
        root = Chunk(
            int.from_bytes(b"ANM", "big"),
            0,
            children=[
                Chunk(
                    int.from_bytes(b"\n", "big"),
                    0,
                    main_data=b"Skeleton 01\0".ljust(52, b"\0"),
                    children=[
                        Chunk(
                            int.from_bytes(b"\t", "big"),
                            0,
                            main_data=(
                                b"Walk\0".ljust(16, b"\0")
                                + struct.pack("<I", 221)
                                + struct.pack("<I", 123)
                                + struct.pack("<I", 209)
                                + struct.pack("<I", 1)
                                + b"Walk.max\0".ljust(16, b"\0")
                                + struct.pack("<II", 456, 209)
                                + bytes(24)
                                + struct.pack("<fff", 1.0, 2.0, 3.0)
                                + bytes(4)
                                + struct.pack("<II", 0, 240)
                                + struct.pack("<II", 29, 25)
                                + bytes(20)
                                + bytes(20)
                            ),
                        )
                    ],
                )
            ],
        )

        records = parse_animation_metadata(root)
        self.assertEqual(len(records), 1)
        self.assertEqual(records[0].name, "Walk")
        self.assertEqual(records[0].frame_start, 0)
        self.assertEqual(records[0].frame_end, 240)
        self.assertEqual(records[0].link_count, 29)
        self.assertEqual(records[0].fps, 25)


class New3dsConverterTests(unittest.TestCase):
    def test_texture_aspect_padding_preserves_image(self):
        image = Image.new("RGBA", (100, 60), (255, 0, 0, 255))
        canvas = _pad_texture_aspect(image, 128, 64)
        self.assertEqual(canvas.size, (128, 64))
        self.assertEqual(canvas.getpixel((64, 32)), (255, 0, 0, 255))

    def test_texture_limits_and_selects_compact_alpha_format(self):
        self.assertEqual(_texture_dimensions(2, 9952), (8, 1024))
        self.assertEqual(_texture_dimensions(100, 60), (128, 64))
        self.assertEqual(_texture_encoding(bytes((20, 30, 40, 255))), ("rgb565", 1))
        self.assertEqual(_texture_encoding(bytes((20, 30, 40, 0))), ("rgba5551", 2))
        self.assertEqual(_texture_encoding(bytes((20, 30, 40, 128))), ("rgba4", 3))

    def test_texture_mip_chain_stops_at_hardware_minimum(self):
        self.assertEqual(_texture_mipmap_levels(8, 8), 0)
        self.assertEqual(_texture_mipmap_levels(256, 64), 3)
        self.assertEqual(_texture_vram_bytes(256, 64), 43520)

    def test_texture_asset_identity_includes_mipmap_recipe(self):
        rgba = bytes((20, 30, 40, 255))
        old_identity = hashlib.sha256(
            struct.pack("<HHB", 8, 8, 1) + rgba
        ).hexdigest()[:24]
        self.assertNotEqual(_texture_asset_digest(8, 8, 1, rgba), old_identity)
        self.assertEqual(
            _texture_asset_digest(8, 8, 1, rgba),
            _texture_asset_digest(8, 8, 1, rgba),
        )

    def test_resolves_base_texture_fallbacks_from_light_pack(self):
        base_texture = {"name": "base"}
        light_texture = {"name": "light"}
        fallback_light_texture = {"name": "light fallback"}
        scene = {
            "textures": {1: base_texture, 5: fallback_light_texture},
            "light_textures": {2: light_texture, 3: light_texture},
            "meshes": [
                {
                    "ftx_faces": [
                        (0x0020, 0, 1, 0, 0, 0),
                        (0x0020, 0, 2, 0, 0, 0),
                        (0x0080, 0, 0, 3, 0, 0),
                        (0x0020, 0, 4, 0, 0, 0),
                        (0x0080, 0, 0, 5, 0, 0),
                    ]
                }
            ],
        }

        textures, unresolved = _mission_texture_sources(scene)

        self.assertIs(textures[(1, 1)], base_texture)
        self.assertIs(textures[(2, 2)], light_texture)
        self.assertIs(textures[(2, 3)], light_texture)
        self.assertIs(textures[(1, 5)], fallback_light_texture)
        self.assertEqual(
            unresolved,
            [{"kind": "base", "texture_id": 4}],
        )

    def test_model_groups_faces_by_material_and_quantizes_attributes(self):
        mesh = {
            "vertices": [
                (-4.0, 1.0, 0.0),
                (4.0, 1.0, 0.0),
                (4.0, 9.0, 4.0),
                (-4.0, 9.0, 4.0),
            ],
            "triangles": [0, 2, 4],
            "quads": [0, 2, 4, 6],
            "ftx_faces": [
                (0x0030, 0, 42, 0, 0, 0),
                (0, 0, 0, 0, 0, 0),
            ],
            "uv_data": [0.0, 0.0, 1.0, 0.0, 1.0, 1.0, 0.0, 0.0],
            "light_uv_data": [],
        }
        data, info = _mesh_binary(mesh)
        (
            signature,
            version,
            header_size,
            vertex_count,
            index_count,
            batch_count,
            sanitized,
            *ranges,
        ) = MODEL_HEADER.unpack_from(data)
        self.assertEqual((signature, version, header_size), (b"C47M", 1, MODEL_HEADER.size))
        self.assertEqual((vertex_count, index_count, batch_count, sanitized), (7, 9, 2, 0))
        self.assertEqual(info["triangles"], 3)

        first_batch = MODEL_BATCH.unpack_from(data, MODEL_HEADER.size)
        second_batch = MODEL_BATCH.unpack_from(data, MODEL_HEADER.size + MODEL_BATCH.size)
        self.assertEqual(first_batch, (42, 0xFFFFFFFF, 0, 3, 0, 0x0030))
        self.assertEqual(
            second_batch,
            (0xFFFFFFFF, 0xFFFFFFFF, 3, 6, 3, 0),
        )

        vertices_offset = MODEL_HEADER.size + batch_count * MODEL_BATCH.size
        indices_offset = vertices_offset + vertex_count * MODEL_VERTEX.size
        indices = struct.unpack_from(f"<{index_count}H", data, indices_offset)
        self.assertTrue(all(0 <= index < vertex_count for index in indices))
        first_vertex = MODEL_VERTEX.unpack_from(data, vertices_offset)
        position_origin = ranges[:3]
        position_scale = ranges[3:6]
        reconstructed_x = position_origin[0] + first_vertex[0] * position_scale[0]
        self.assertAlmostEqual(reconstructed_x, -4.0, delta=position_scale[0])
        self.assertEqual(_runtime_position((1.0, 2.0, 3.0)), (1.0, 2.0, 3.0))
        self.assertEqual(ranges[1], 5.0)
        self.assertEqual(ranges[2], 2.0)

    def test_runtime_matrix_preserves_source_vertical_axis_and_translation(self):
        source = (
            (1.0, 2.0, 3.0, 0.0),
            (4.0, 5.0, 6.0, 0.0),
            (7.0, 8.0, 9.0, 0.0),
            (10.0, 11.0, 12.0, 1.0),
        )

        self.assertEqual(
            _runtime_matrix(source),
            source,
        )

    def test_model_preserves_lightmap_uvs_and_material_ids(self):
        mesh = {
            "vertices": [(0.0, 0.0, 0.0), (1.0, 0.0, 0.0), (0.0, 1.0, 0.0)],
            "triangles": [0, 2, 4],
            "quads": [],
            "ftx_faces": [(0x00F0, 0, 42, 7, 0, 0)],
            "uv_data": [0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 0.0, 0.0],
            "light_uv_data": [
                0.25,
                0.75,
                0.5,
                0.5,
                0.75,
                0.25,
                0.0,
                0.0,
            ],
        }
        data, info = _mesh_binary(mesh)

        batch = MODEL_BATCH.unpack_from(data, MODEL_HEADER.size)
        vertices_offset = MODEL_HEADER.size + MODEL_BATCH.size
        vertex = MODEL_VERTEX.unpack_from(data, vertices_offset)

        self.assertEqual(batch, (42, 7, 0, 3, 0, 0x00F0))
        self.assertEqual(info["batches"], 1)
        self.assertNotEqual(vertex[5:7], (0, 0))
        self.assertEqual(vertex[7:], (255, 255, 255, 255))

    def test_model_matches_source_lightmap_corner_order_and_color_table(self):
        mesh = {
            "vertices": [
                (0.0, 0.0, 0.0),
                (1.0, 0.0, 0.0),
                (0.0, 1.0, 0.0),
            ],
            "triangles": [0, 2, 4],
            "quads": [],
            "ftx_faces": [(0x02F0, 0, 42, 0xFFFF, 0, 1)],
            "uv_data": [
                0.0, 0.0,
                1.0, 0.0,
                1.0, 1.0,
                0.0, 1.0,
            ],
            "light_uv_data": [
                0.1, 0.2,
                0.3, 0.4,
                0.5, 0.6,
                0.7, 0.8,
            ],
        }
        colors = bytes(
            (
                255, 0, 0, 255,
                0, 255, 0, 255,
                0, 0, 255, 255,
                255, 255, 0, 255,
            )
        )

        data, _ = _mesh_binary(mesh, colors)

        header = MODEL_HEADER.unpack_from(data)
        vertex_count = header[3]
        batch_count = header[5]
        ranges = header[7:]
        vertices_offset = MODEL_HEADER.size + batch_count * MODEL_BATCH.size
        vertices = [
            MODEL_VERTEX.unpack_from(data, vertices_offset + i * MODEL_VERTEX.size)
            for i in range(vertex_count)
        ]
        light_uvs = [
            (
                ranges[10] + vertex[5] * ranges[12],
                ranges[11] + vertex[6] * ranges[13],
            )
            for vertex in vertices
        ]

        self.assertEqual(
            [vertex[7:] for vertex in vertices],
            [
                (255, 0, 0, 255),
                (0, 255, 0, 255),
                (255, 255, 0, 255),
            ],
        )
        for actual, expected in zip(light_uvs, ((0.1, 0.2), (0.3, 0.4), (0.7, 0.8))):
            self.assertAlmostEqual(actual[0], expected[0], places=4)
            self.assertAlmostEqual(actual[1], expected[1], places=4)

    def test_scene_cells_reference_every_object(self):
        identity = (
            (1.0, 0.0, 0.0, 0.0),
            (0.0, 1.0, 0.0, 0.0),
            (0.0, 0.0, 1.0, 0.0),
            (0.0, 0.0, 0.0, 1.0),
        )
        translated = identity[:3] + ((0.0, 0.0, 5000.0, 1.0),)
        mesh = {"key": (7,)}
        scene = {
            "objects": [
                {
                    "type": 1,
                    "flags": 0,
                    "path": ("PROT", "first"),
                    "matrix": identity,
                    "mesh": mesh,
                },
                {
                    "type": 1,
                    "flags": 0,
                    "path": ("PROT", "second"),
                    "matrix": translated,
                    "mesh": mesh,
                },
            ]
        }
        model_info = [{"bounds": (-1, -1, -1, 1, 1, 1)}]
        with tempfile.TemporaryDirectory() as temporary_directory:
            path = Path(temporary_directory) / "scene.c47s"
            _write_scene(path, scene, {(7,): 0}, model_info)
            data = path.read_bytes()

        header = SCENE_HEADER.unpack_from(data)
        object_count, cell_count = header[3:5]
        object_offset, cell_offset, refs_offset, strings_offset = header[9:13]
        self.assertEqual(object_count, 2)
        first_object = SCENE_OBJECT.unpack_from(data, object_offset)
        self.assertEqual(first_object[7], 0xFFFFFFFF)
        second_object = SCENE_OBJECT.unpack_from(
            data,
            object_offset + SCENE_OBJECT.size,
        )
        self.assertEqual(second_object[8 + 14], 5000.0)
        self.assertGreaterEqual(cell_count, 2)
        self.assertEqual(object_offset, SCENE_HEADER.size)
        self.assertEqual(cell_offset, object_offset + 2 * SCENE_OBJECT.size)
        cells = [
            SCENE_CELL.unpack_from(data, cell_offset + i * SCENE_CELL.size)
            for i in range(cell_count)
        ]
        self.assertEqual(sum(cell[-1] for cell in cells), 6)
        references = struct.unpack_from(
            f"<{(strings_offset - refs_offset) // 4}I",
            data,
            refs_offset,
        )
        self.assertEqual(sorted(set(references)), [0, 1])


if __name__ == "__main__":
    unittest.main()
