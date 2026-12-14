"""Headless numeric tests for Steep spot tools. All sidecars live in a temporary QA directory."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

import numpy as np
import tifffile


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--cli', required=True, type=Path)
    parser.add_argument('--output', type=Path, default=Path('test-output'))
    parser.add_argument('--object', action='store_true', help='also exercise installed SAM and LaMa')
    parser.add_argument('--missing-sam', action='store_true', help='expect LaMa but no selection model in the test environment')
    parser.add_argument('--photo', type=Path, help='optional 16-bit RGB TIFF for a known-background repair check')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    d = Path(tempfile.mkdtemp(prefix='retouch-', dir=args.output)).resolve()
    print('Fixtures', d, flush=True)
    cli = args.cli.resolve()
    env = dict(os.environ, RT_CACHE=str(d / 'cache'), OMP_NUM_THREADS='4', STEEP_EDIT_TRACE='1')
    env.setdefault('RT_SETTINGS', str(d / 'settings'))
    env['PATH'] = str(cli.parent) + os.pathsep + env['PATH']
    y, x = np.mgrid[:384, :512]
    ramp = 12000 + x*36 + y*21 + 1200*np.sin(x*np.pi/4) + 600*np.sin(y*np.pi/3)
    texture = np.repeat(ramp.astype('uint16')[..., None], 3, axis=2)
    source = d / 'ramp.tif'
    tifffile.imwrite(source, texture, photometric='rgb')

    def render(name, method=-1, feather=.4, opacity=1., version=4, stroke='', pick='', draft=False, tx=256, ty=192, extra='', expect_failure=False):
        pp3 = d / (name + '.pp3')
        params = '[Version]\nVersion=353\n[Spot removal]\nEnabled='
        if method < 0:
            params += 'false\n'
        else:
            params += f'true\nSpot1=112;192;{tx};{ty};32;{feather};{opacity};{method};{version};0;{int(draft)};\n'
        if stroke:
            params += 'SpotStroke1=' + stroke + '\n'
        if pick:
            params += 'SpotObject1=' + pick + '\n'
        pp3.write_text(params + extra, encoding='ascii')
        output = d / (name + '.tif')
        r = subprocess.run([str(cli), '-p', str(pp3), '-o', str(output), '-t', '-b16', '-c', str(source)],
                           env=env, capture_output=True, timeout=180)
        (d / (name + '.log')).write_bytes(r.stdout + r.stderr)
        if expect_failure:
            assert r.returncode and not output.exists(), 'failed pick produced output'
            assert b'No usable object selection' in r.stdout + r.stderr
            assert b'terminate called' not in r.stderr
            return
        if r.returncode or not output.exists():
            raise RuntimeError(name + ' ' + r.stderr.decode(errors='replace')[-700:])
        image = tifffile.imread(output)
        core = image[174:210,238:274,1].astype(float)
        print(f'{name} mean={core.mean():.1f} std={core.std():.1f}', flush=True)
        return image

    base = render('clean')
    for method in [0, 1, 2]:
        assert np.array_equal(base, render('disabled'+str(method), method, opacity=0))
    clone = render('clone', 0)
    half = render('half', 0, opacity=.5)
    assert clone[192,256,1] < half[192,256,1] < base[192,256,1]
    legacy = render('legacy', 2, version=3)
    assert legacy[174:210,238:274,1].std() == 0
    for name, result in [('erase', render('erase', 2)), ('hard', render('hard', 2, 0)),
                         ('stroke', render('stroke', 2, 0, stroke='256;192;260;192;')),
                         ('heal', render('heal', 1)), ('legacy-hard', render('legacy-hard', 2, 0, version=3))]:
        core = result[174:210,238:274,1]
        assert core.min() > 0 and core.std() > 300, name
        outside = ((x-256)**2+(y-192)**2 > 55**2)
        assert np.array_equal(result[outside], base[outside]), name
    assert render('corner', 2, 0, tx=2, ty=2)[2,2,1] > 0
    overlap = render('overlap', 2, 0, extra='Spot2=112;192;275;192;32;0.1;1;2;4;0;0;\n')
    assert overlap[:, :, 1].min() > 0
    if args.object or args.missing_sam:
        source = d / 'disk.tif'
        texture[(x-256)**2+(y-192)**2 < 56**2] = [51000,3300,3200]
        tifffile.imwrite(source, texture, photometric='rgb')
        original = render('disk-base')
        params = dict(method=4, stroke='256;192;', pick='1.5;0;256;192;1;')
        assert np.array_equal(render('draft', draft=True, **params), original)
        params['pick'] += '240;192;-9;'
        if args.missing_sam:
            render('no-selection', expect_failure=True, **params)
        else:
            protected = (x-240)**2+(y-192)**2 <= 9**2
            inside = ((x-256)**2+(y-192)**2 < 54**2) & ((x-240)**2+(y-192)**2 > 10**2)
            # A second repair with the same prompts adds a brush correction.
            # Both picks run in one process, as they do when refining an outline.
            extra = ('Spot2=112;192;256;192;32;0.4;1.0;4;4;0;0;\n'
                     'SpotStroke2=256;192;\n'
                     'SpotObject2=1.5;0;256;192;1;240;192;-9;240;192;5;\n')
            env.pop('STEEP_NO_PICK_REUSE', None)
            painted = render('paint-reuse', opacity=.3, extra=extra, **params)
            assert b'reused selection before paint' in (d / 'paint-reuse.log').read_bytes()
            env['STEEP_NO_PICK_REUSE'] = '1'
            fresh = render('paint-fresh', opacity=.3, extra=extra, **params)
            assert b'reused selection before paint' not in (d / 'paint-fresh.log').read_bytes()
            assert np.array_equal(painted, fresh), 'selection reuse changed pixels'
            assert not np.array_equal(painted[192,240], original[192,240]), 'paint was ignored'
            assert np.array_equal(painted[192,233], original[192,233]), 'remaining protection lost'
            env.pop('STEEP_NO_PICK_REUSE')
            for name in ['remove', 'neural']:
                if name == 'neural':
                    env['STEEP_NO_SOURCE_MATCH'] = '1'
                    env['STEEP_NO_REPAIR_CACHE'] = '1'
                result = render(name, **params)
                assert np.array_equal(result[protected], original[protected]), 'protected pixels changed'
                assert not np.array_equal(result[192,267], original[192,267]), 'picked defect unchanged'
                assert np.array_equal(result[0], original[0]), 'top edge changed'
                error = np.abs(result[inside].astype(float) - base[inside]).mean()
                print(f'{name} mean absolute error={error:.3f}', flush=True)
                assert error < (1500 if name == 'neural' else 50), 'poor reconstruction'
                if name == 'remove':
                    assert b'accepted=1' in (d / 'remove.log').read_bytes()
    if args.photo:
        photo = tifffile.imread(args.photo)
        assert photo.dtype == np.uint16 and photo.ndim == 3 and photo.shape[2] == 3
        h, w = photo.shape[:2]
        assert h >= 384 and w >= 512
        crop = photo[h//2-192:h//2+192, w//2-256:w//2+256].copy()
        source = d / 'photo.tif'
        tifffile.imwrite(source, crop, photometric='rgb')
        reference = render('photo-clean')
        defect = (x-256)**2+(y-192)**2 < 23**2
        crop[defect] = [62000, 1500, 1500]
        source = d / 'defect.tif'
        tifffile.imwrite(source, crop, photometric='rgb')
        damaged = render('photo-damaged')
        env.pop('STEEP_NO_SOURCE_MATCH', None)
        for method, name in [(2, 'photo-erase'), (4, 'photo-remove')]:
            result = render(name, method, stroke='256;192;')
            def error(image):
                return np.abs(image[defect].astype(float)-reference[defect]).mean()
            print(f'{name} interior error {error(damaged):.1f} -> {error(result):.1f}', flush=True)
            assert error(result) < error(damaged)
            outside = (x-256)**2+(y-192)**2 > 50**2
            assert np.array_equal(result[outside], reference[outside])
    print('Retouch checks passed')


if __name__ == '__main__':
    main()
