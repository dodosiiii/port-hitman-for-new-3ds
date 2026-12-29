"""Read-only parser for Hitman: Codename 47 animation metadata records."""

from __future__ import annotations

import struct
from dataclasses import dataclass
from pathlib import Path
from typing import Iterable

from tools.c47_phase1 import Chunk


@dataclass(frozen=True)
class AnimationMetadata:
    skeleton: str
    name: str
    source_name: str
    raw_offset: int
    key_count: int
    frame_start: int
    frame_end: int
    link_count: int
    fps: int
    origin: tuple[float, float, float]
    raw_words: tuple[int, ...]


def _nul_string(data: bytes, start: int, size: int) -> str:
    end = data.find(b"\0", start, start + size)
    if end < 0:
        end = start + size
    return data[start:end].decode("latin-1")


def parse_animation_metadata(root: Chunk) -> list[AnimationMetadata]:
    """Extract the text metadata records present in C47's old ANM container."""
    result: list[AnimationMetadata] = []
    for skeleton_chunk in root.children:
        if not skeleton_chunk.children or not skeleton_chunk.main_data:
            continue
        skeleton = _nul_string(skeleton_chunk.main_data, 0, 52)
        for record_chunk in skeleton_chunk.children:
            data = record_chunk.main_data
            if len(data) < 132:
                continue

            name = _nul_string(data, 0, 16)
            source_name = _nul_string(data, 32, 16)
            raw_offset, key_count = struct.unpack_from("<II", data, 48)
            frame_start, frame_end = struct.unpack_from("<II", data, 96)
            link_count, fps = struct.unpack_from("<II", data, 104)
            origin = struct.unpack_from("<fff", data, 80)
            raw_words = struct.unpack_from("<33I", data, 0)
            result.append(AnimationMetadata(
                skeleton=skeleton,
                name=name,
                source_name=source_name,
                raw_offset=raw_offset,
                key_count=key_count,
                frame_start=frame_start,
                frame_end=frame_end,
                link_count=link_count,
                fps=fps,
                origin=origin,
                raw_words=raw_words,
            ))
    return result


def animation_metadata_by_name(
    records: Iterable[AnimationMetadata],
) -> dict[str, AnimationMetadata]:
    return {record.name: record for record in records}
