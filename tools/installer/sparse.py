# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Android sparse RAW/FILL images. FILL zeros replace stale filesystem bytes."""
import hashlib
import os
import struct
from pathlib import Path

BLOCK = 4096
MAGIC = 0xED26FF3A
# AOSP system/core/libsparse/sparse_format.h
MAGIC_SIZE = 4
FILE_HEADER_SIZE = 28
CHUNK_HEADER_SIZE = 12
FILL_SIZE = 4
CRC32_SIZE = 4
CHUNK_TYPE_RAW = 0xCAC1
CHUNK_TYPE_FILL = 0xCAC2
CHUNK_TYPE_DONT_CARE = 0xCAC3
CHUNK_TYPE_CRC32 = 0xCAC4


def _read_exact(stream, size, source):
    data = stream.read(size)
    if len(data) != size:
        raise ValueError(f'Short read from {source}: expected {size} bytes, got {len(data)}')
    return data


def _read_header(stream):
    stream.seek(0)
    header = stream.read(FILE_HEADER_SIZE)
    if len(header) < MAGIC_SIZE or struct.unpack_from('<I', header)[0] != MAGIC:
        return None
    if len(header) != FILE_HEADER_SIZE:
        raise ValueError('Truncated sparse image header')
    magic, major, minor, fh, ch, block, total, chunks, crc = struct.unpack('<IHHHHIIII', header)
    if major != 1 or fh != FILE_HEADER_SIZE or ch != CHUNK_HEADER_SIZE or block != BLOCK:
        raise ValueError('Unsupported sparse image format')
    return block * total, chunks


def _read_chunk(stream, source):
    kind, _, count, size = struct.unpack('<HHII', _read_exact(stream, CHUNK_HEADER_SIZE, source))
    length = count * BLOCK
    if kind == CHUNK_TYPE_RAW:
        payload = length
    elif kind == CHUNK_TYPE_FILL:
        payload = FILL_SIZE
    elif kind == CHUNK_TYPE_DONT_CARE:
        payload = 0
    elif kind == CHUNK_TYPE_CRC32:
        if count:
            raise ValueError(f'CRC32 sparse chunk has nonzero block count in {source}')
        payload = CRC32_SIZE
    else:
        raise ValueError(f'Unknown sparse chunk type {kind:#x} in {source}')
    if size != CHUNK_HEADER_SIZE + payload:
        raise ValueError(f'Invalid sparse chunk size {size} for type {kind:#x} in {source}')
    return kind, length, payload


def logical_size(path):
    with Path(path).open('rb') as stream:
        file_size = stream.seek(0, 2)
        header = _read_header(stream)
    return header[0] if header else file_size


def encode(source, destination, first_lba=None):
    """Stream conversion; patch FAT32 hidden-sector fields when installing ESP."""
    size = Path(source).stat().st_size
    if size % BLOCK:
        raise ValueError('Image must have a 4 KiB logical length')
    chunk_size = 4 * 1024 * 1024
    expected_chunks = (size + chunk_size - 1) // chunk_size
    header = struct.pack('<IHHHHIIII', MAGIC, 1, 0, FILE_HEADER_SIZE, CHUNK_HEADER_SIZE, BLOCK, size // BLOCK, expected_chunks, 0)
    zero = bytes(chunk_size)
    with Path(source).open('rb') as src, Path(destination).open('wb') as dst:
        dst.write(header)
        chunks = 0
        while data := src.read(chunk_size):
            offset = src.tell() - len(data)
            if first_lba is not None:
                if offset == 0:
                    if data[82:90] != b'FAT32   ' or struct.unpack_from('<H', data, 11)[0] != BLOCK:
                        raise ValueError('Expected a 4 KiB-sector FAT32 ESP')
                    backup = struct.unpack_from('<H', data, 50)[0] * BLOCK
                patch = bytearray(data)
                for at in (28, backup + 28):
                    if offset <= at < offset + len(patch):
                        struct.pack_into('<I', patch, at - offset, first_lba)
                data = bytes(patch)
            count = len(data) // BLOCK
            # All-zero extents are explicit FILL, never DONT_CARE on reused space.
            if (len(data) == chunk_size and data == zero) or (len(data) != chunk_size and data == bytes(len(data))):
                dst.write(struct.pack('<HHIII', CHUNK_TYPE_FILL, 0, count, CHUNK_HEADER_SIZE + FILL_SIZE, 0))
            else:
                dst.write(struct.pack('<HHII', CHUNK_TYPE_RAW, 0, count, CHUNK_HEADER_SIZE + len(data)))
                dst.write(data)
            chunks += 1
        if chunks != expected_chunks:
            raise ValueError(f'Source length changed while encoding {source}')


def zero_image(path, partition_bytes):
    """Android sparse FILL-zero image spanning an entire partition so reused blocks read back zero."""
    blocks = partition_bytes // BLOCK
    if blocks < 1 or partition_bytes % BLOCK:
        raise ValueError('Partition size is not a whole number of blocks')
    data = struct.pack('<IHHHHIIII', MAGIC, 1, 0, FILE_HEADER_SIZE, CHUNK_HEADER_SIZE, BLOCK, blocks, 1, 0)
    data += struct.pack('<HHIII', CHUNK_TYPE_FILL, 0, blocks, CHUNK_HEADER_SIZE + FILL_SIZE, 0)
    Path(path).write_bytes(data)


def write(source, device):
    """Write SOURCE, sparse or raw, to DEVICE as fastboot flash would: RAW and FILL chunks written, DONT_CARE left as it
    is. Then read back every written range, past the page cache, and refuse any difference."""
    written = []
    piece = 4 << 20
    with Path(source).open('rb') as src, Path(device).open('r+b') as dst:
        file_size = src.seek(0, 2)
        header = _read_header(src)
        capacity = dst.seek(0, 2)
        need_size = header[0] if header else file_size
        if need_size > capacity:
            raise ValueError(f'{source} ({need_size} bytes) does not fit {device} ({capacity} bytes)')

        def put(offset, data):
            dst.seek(offset)
            if dst.write(data) != len(data):
                raise ValueError(f'{device} did not accept the complete write at byte {offset}')
            written.append((offset, len(data), hashlib.sha256(data).digest()))

        if header:
            total_chunks = header[1]
            # Validate every chunk header, logical span, and payload bound before modifying DEVICE.
            offset = 0
            for _ in range(total_chunks):
                _, length, payload = _read_chunk(src, source)
                if offset + length > need_size:
                    raise ValueError(f'Sparse image exceeds its logical size in {source}')
                if src.tell() + payload > file_size:
                    raise ValueError(f'Truncated sparse chunk payload in {source}')
                src.seek(payload, 1)
                offset += length
            if offset != need_size or src.tell() != file_size:
                raise ValueError(f'Inconsistent sparse image length in {source}')

            src.seek(FILE_HEADER_SIZE)
            offset = 0
            for _ in range(total_chunks):
                kind, length, _ = _read_chunk(src, source)
                if offset + length > need_size:
                    raise ValueError(f'Sparse image exceeds its logical size in {source}')
                if kind == CHUNK_TYPE_RAW:
                    for at in range(0, length, piece):
                        put(offset + at, _read_exact(src, min(piece, length - at), source))
                elif kind == CHUNK_TYPE_FILL:
                    fill = _read_exact(src, FILL_SIZE, source) * (piece // FILL_SIZE)
                    for at in range(0, length, piece):
                        put(offset + at, fill[:min(piece, length - at)])
                elif kind == CHUNK_TYPE_CRC32:
                    _read_exact(src, CRC32_SIZE, source)
                offset += length
            if offset != need_size or src.read(1):
                raise ValueError(f'Source length changed while writing {source}')
        else:
            src.seek(0)
            offset = 0
            while offset < need_size:
                data = _read_exact(src, min(piece, need_size - offset), source)
                put(offset, data)
                offset += len(data)
            if src.read(1):
                raise ValueError(f'Source grew while writing {source}')
        dst.flush()
        os.fsync(dst.fileno())
        os.posix_fadvise(dst.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
        for offset, length, want in written:
            dst.seek(offset)
            data = dst.read(length)
            if len(data) != length or hashlib.sha256(data).digest() != want:
                raise ValueError(f'{device} does not read back what was written at byte {offset}')
    return sum(length for _, length, _ in written)
