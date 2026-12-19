# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
"""Independent v3 envelope, asymmetric profile interpolation and paired rank vectors."""
import hashlib
from pathlib import Path
import statistics
import struct
import subprocess
import sys
import tempfile
from combined_vectors import f, gains, profile

def blob(value):
    data = value.encode() if isinstance(value, str) else value
    return struct.pack('<I', len(data)) + data

def envelope(body):
    return b'FILMKORN_DECODER 3\n' + hashlib.sha256(body).hexdigest().encode() + b'\n' + body

def build(directory):
    flat = profile()
    (directory/'flat').write_bytes(flat)
    header, _ = flat.split(b'\npayload\n', 1)
    body = header.split(b'\n', 2)[2] + b'\npayload\n' + struct.pack('<4f', 1, 1, 1, 1)*(256*192)
    (directory/'unity-flat').write_bytes(b'CINEPRINT_FLAT 1\n'+hashlib.sha256(body).hexdigest().encode()+b'\n'+body)
    geometry = struct.pack('<II', 2028, 1520)
    scale = f(.2318539172410965)
    recipe = (geometry + bytes([1]) + blob('roll A')
              + blob('Filmkorn Technical RGB v1 / Resolve linear Rec.709 / As Shot / +1 EV')
              + blob('test') + blob('scanner RGB') + blob('normalized scanner signal') + blob('test')
              + struct.pack('<B4fB', 1, 0, 0, 0, scale, 0))
    rect = (1006, 757, 1022, 761)
    samples, products = [], []
    for y in range(rect[1], rect[3]):
        for x in range(rect[0], rect[2]):
            rgb = [f(v*scale) for v in [(x%16+1)/16, (17-x%16)/16, (y%4+1)/4]]
            samples.append(rgb)
            products.append([f(v*h) for v,h in zip(rgb,gains(x+.5,y+.5,1))])
    def median(population):
        return struct.pack('<3f',*(statistics.median(c) for c in zip(*population)))
    raw_key = hashlib.sha256(recipe + bytes([0])).hexdigest()
    corrected_key = hashlib.sha256(recipe + bytes([1]) + blob(flat.split(b'\n')[1])).hexdigest()
    settings = bytes([1])+recipe+bytes([1,1,0,0,1,1])+struct.pack('<9f',*([1.,1.,0.]*3))+bytes([0])+struct.pack('<3f',1,1,1)
    raw = bytes([1])+geometry+median(samples)+blob(raw_key)+bytes([1])+struct.pack('<4Id',*rect,17)+blob('manual native')
    # No statistical override. Manual origin, optically confirmed, full RGB.
    prefix = settings+bytes([1])+blob(flat)+raw+bytes([0,1,0,1,1])
    values = b''.join(struct.pack('<3f',*v) for v in samples)
    body = prefix+median(products)+blob(corrected_key)+struct.pack('<I',len(samples))+values
    (directory/'paired').write_bytes(envelope(body))
    for version in (4,5):
        selected = body + bytes([version])
        (directory/f'paired-v{version}').write_bytes(f'FILMKORN_DECODER {version}\n'.encode()+
            hashlib.sha256(selected).hexdigest().encode()+b'\n'+selected)
    # Independent 4097-pixel unretained strict pair on a unity profile.
    unity = (directory/'unity-flat').read_bytes()
    unity_key = hashlib.sha256(recipe + bytes([1]) + blob(unity.split(b'\n')[1])).hexdigest()
    strict = bytearray(settings)
    strict[1+len(recipe)+3] = 1
    large_rect = (500,500,517,741)
    for name, red, corrected in [('large-strict', .125, .125),
                                 ('large-strict-tiny', 1e-10, .125),
                                 ('large-strict-floor', f(1/3839), .125),
                                 ('large-strict-corrected-floor', .125, f(1/3839))]:
        lock = (bytes([1])+geometry+struct.pack('<3f',red,.2,.3)+blob(raw_key)+bytes([1])
                +struct.pack('<4Id',*large_rect,17)+blob('manual native'))
        suffix = bytes([0,1,0,1,1])+struct.pack('<3f',corrected,.2,.3)+blob(unity_key)+struct.pack('<I',0)
        (directory/name).write_bytes(envelope(strict+bytes([1])+blob(unity)+lock+suffix))
    for name,payload in {
        'false-median':prefix+struct.pack('<3f',1,1,1)+body[len(prefix)+12:],
        'wrong-map':body.replace(corrected_key.encode(),b'f'*64),
        'wrong-source':body.replace(raw_key.encode(),b'e'*64),
        'missing-sample':body[:-12],
        'nan-sample':body[:-4]+struct.pack('<f',float('nan')),
        'extra':body+b'!', 'bad-origin':prefix[:-3]+bytes([10])+body[len(prefix)-2:],
        'oversized':body[:-len(values)-4]+struct.pack('<I',4097)+values,
    }.items(): (directory/name).write_bytes(envelope(payload))

if __name__=='__main__':
    with tempfile.TemporaryDirectory() as tmp:
        build(Path(tmp))
        subprocess.run([sys.argv[1],tmp],check=True)
