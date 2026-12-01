"""Downsample a 3D Gaussian Splatting .ply to the N most important splats.

Importance = opacity * geometric-mean scale: opaque, larger splats carry most of
the visible image; tiny or nearly transparent ones are dropped first.

Usage: python -I downsample_ply.py <in.ply> <out.ply> <count>
"""
import sys
import numpy as np

src, dst, count = sys.argv[1], sys.argv[2], int(sys.argv[3])

with open(src, 'rb') as f:
    header_lines = []
    while True:
        line = f.readline()
        header_lines.append(line)
        if line.strip() == b'end_header':
            break
    header = b''.join(header_lines).decode('ascii')
    props = [l.split()[2] for l in header.splitlines() if l.startswith('property float')]
    n = int([l for l in header.splitlines() if l.startswith('element vertex')][0].split()[2])
    assert 'binary_little_endian' in header
    dtype = np.dtype([(p, '<f4') for p in props])
    data = np.frombuffer(f.read(n * dtype.itemsize), dtype=dtype, count=n)

opacity = 1.0 / (1.0 + np.exp(-data['opacity'].astype(np.float64)))
log_scale = (data['scale_0'] + data['scale_1'] + data['scale_2']).astype(np.float64) / 3.0
importance = opacity * np.exp(log_scale)
finite = np.isfinite(importance)
importance[~finite] = -1.0

keep = np.argsort(-importance)[:min(count, n)]
keep.sort()   # keep original order
out = data[keep]

xyz = np.stack([out['x'], out['y'], out['z']], axis=1).astype(np.float64)
center = xyz.mean(axis=0)
rms = np.sqrt(((xyz - center) ** 2).sum(axis=1).mean())
print(f'input {n} splats -> output {len(out)}')
print(f'center {center.round(4)}, rms radius {rms:.4f}')
print(f'kept opacity: median {np.median(opacity[keep]):.3f}, dropped median {np.median(np.delete(opacity, keep)):.3f}')

new_header = header.replace(f'element vertex {n}', f'element vertex {len(out)}')
with open(dst, 'wb') as f:
    f.write(new_header.encode('ascii'))
    f.write(out.tobytes())
print('wrote', dst)
