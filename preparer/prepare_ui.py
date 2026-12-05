"""Prepare Asphalt 4 screen-space textures from the original BAR. Requires Pillow and NumPy."""
import argparse
import struct
import zlib
from pathlib import Path
from zipfile import ZipFile

import numpy as np
from PIL import Image

def entries(bar):
    length, total = struct.unpack_from('<II', bar)
    end = 8 + length
    assert end + total == len(bar)
    i, records = 8, []
    while i < end:
        j = bar.index(0, i, end)
        records.append((bar[i:j].decode('ascii').lower(), int.from_bytes(bar[j+1:j+5], 'big')))
        i = j + 5
    for (name, off), (_, stop) in zip(records, records[1:] + [('',total)]):
        data = bar[end+(off & 0x7fffffff):end+(stop & 0x7fffffff)]
        if off >> 31:
            expected = int.from_bytes(data[:4],'big')
            data = zlib.decompress(data[4:])
            if len(data) != expected:
                raise ValueError(name)
        yield name, data

def bsp(data):
    count = struct.unpack_from('<H',data,1)[0]
    rects = [struct.unpack_from('<4H',data,4+i*9) for i in range(count)]
    if data[0] in (0x32,0x24):
        channels = 4 if data[0] == 0x32 else 3
        minimum = max(x+w for x,y,w,h in rects)
        for w in range(minimum,1025):
            h = max(y+h for x,y,w0,h in rects)
            # A few language sheets contain unused margins on both axes.
            for height in range(h,min(1024,h+32)+1):
                size = w*height*channels
                pos = len(data)-size-8
                if pos >= 0 and data[pos:pos+8] == struct.pack('<HHI',w,height,size):
                    pixels = np.frombuffer(data,'u1',size,pos+8).reshape(height,w,channels)
                    if channels == 4:
                        pixels = pixels[:,:,[1,2,3,0]]
                    return Image.fromarray(pixels).convert('RGBA'), rects
    elif data[0] == 8:
        p = data.index(bytes.fromhex('08880101'))
        w,h = struct.unpack_from('<HH',data,p-4)
        count = data[p+4] or 256
        palette = np.frombuffer(data,'u1',3*count,p+5).reshape(count,3)[:,::-1]
        indexes = np.frombuffer(data[-w*h:],'u1').reshape(h,w)
        rgb = palette[indexes]
        alpha = np.where(np.all(rgb == (255,0,255),axis=2),0,255).astype('u1')
        return Image.fromarray(np.dstack((rgb,alpha))),rects
    raise ValueError('Unsupported BSP payload')

def rle(data):
    mode,w,h,_,size = struct.unpack_from('<HHHHI',data)
    bits = 6 if mode == 2 else 4
    if mode not in (0,1,2):
        raise ValueError('Unsupported HUD RLE')
    palette = np.frombuffer(data,'<u2',1<<bits,12)
    stream = np.frombuffer(data,'u1',size,12+2*len(palette))
    if mode == 0:
        indexes = np.stack((stream & 15,stream >> 4),axis=1).flatten()[:w*h]
    else:
        indexes = np.repeat(stream & (len(palette)-1),1+(stream>>bits))
    words = palette[indexes].reshape(h,w)
    rgb = [((words >> shift & 15)*16 + (words >> extra & 1)*8) for shift,extra in ((8,14),(4,13),(0,12))]
    rgb[2] = np.where(words==0,8,rgb[2])
    rgba = np.stack([*rgb,np.full_like(words,255)],axis=-1).astype('u1')
    rgba[words==0xff0f] = 0
    return Image.fromarray(rgba),[(0,0,w,h)]

def pot(n):
    return max(8,1<<(n-1).bit_length())

def tiled(sheet):
    height,width = sheet.shape[:2]
    order = sorted(range(64), key=lambda i: sum(
        (((i%8)>>b&1)<<(2*b)) + (((i//8)>>b&1)<<(2*b+1)) for b in range(3)))
    tiles = sheet.reshape(height//8,8,width//8,8,-1).transpose(0,2,1,3,4)
    return tiles.reshape(-1,64,sheet.shape[-1])[:,order].tobytes()

def original_page(image,name):
    w,h=image.size
    page=np.zeros((pot(h),pot(w),4),dtype='u1')
    pixels=np.array(image)
    if name.startswith('font_') or name=='moneyfontsmall.rle':
        a=pixels[:,:,3].astype('u4')
        pixels[:,:,3]=a+(a*(255-a)+127)//255
    page[:h,:w]=pixels[:,:,::-1]
    logical_width=1<<(w-1).bit_length()
    logical_height=1<<(h-1).bit_length()
    if min(logical_width,logical_height)<8:
        page=np.repeat(np.repeat(page[:logical_height,:logical_width],pot(h)//logical_height,axis=0),pot(w)//logical_width,axis=1)
    return tiled(page)

def bake(name, image, rects):
    image_width,image_height = image.size
    pieces = []
    for x,y,w,h in sorted(set(rects)):
        if not w or not h:
            continue
        if x+w > image_width or y+h > image_height:
            raise ValueError(f'{name} sprite exceeds sheet')
        nw,nh = max(1,(5*w+3)//6),max(1,(3*h+2)//4)
        piece = image.crop((x,y,x+w,y+h)).convert('RGBa').resize((nw,nh),Image.Resampling.LANCZOS).convert('RGBA')
        pieces.append(((x,y,w,h),np.array(piece)))
    pieces.sort(key=lambda p:-p[1].shape[0])
    width = max(pot(image_width),pot(max(p.shape[1]+2 for _,p in pieces)))
    while True:
        x=y=row=0
        packed=[]
        for rect,p in pieces:
            h,w = p.shape[:2]
            if x+w+2 > width:
                x,y,row = 0,y+row,0
            packed.append((rect,x+1,y+1,p))
            x += w+2
            row = max(row,h+2)
        height = pot(y+row)
        if height<=1024 and width<=1024:
            break
        if width>=1024:
            raise ValueError(f'{name} exceeds GPU atlas limits')
        width*=2
    sheet=np.zeros((height,width,4),dtype='u1')
    records=bytearray()
    for rect,x,y,p in packed:
        h,w=p.shape[:2]
        sheet[y-1:y+h+1,x-1:x+w+1]=np.pad(p,((1,1),(1,1),(0,0)),mode='edge')
        records.extend(struct.pack('<8H',*rect,x,y,w,h))
    return struct.pack('<4s5I',b'UI20',pot(image_width),pot(image_height),width,height,len(packed))+records+tiled(sheet[:,:,::-1])

def prepare(ipa,destination):
    destination.mkdir(parents=True,exist_ok=True)
    with ZipFile(ipa) as archive:
        data=archive.read('Payload/ASPHALT4.app/main.bar')
    names=[]
    for path,raw in entries(data):
        name=path.rsplit('\\',1)[-1]
        if path.startswith('textures\\') and name.endswith('.bsp') and name!='snow.bsp':
            image,rects=bsp(raw)
        elif path.startswith('textures\\interf\\') and name.endswith('.rle') and not name.startswith('envsky'):
            image,rects=rle(raw)
            if name=='moneyfontsmall.rle':
                rects=[(x,0,16,image.height) for x in range(0,image.width,16)]
        else:
            continue
        if name in names:
            raise ValueError(f'Duplicate texture key {name}')
        names.append(name)
        (destination/(name+'.orig')).write_bytes(original_page(image,name))
        if name.startswith('font_') or name=='moneyfontsmall.rle':
            pixels=np.array(image)
            alpha=pixels[:,:,3].astype('u4')
            pixels[:,:,3]=alpha+(alpha*(255-alpha)+127)//255
            image=Image.fromarray(pixels)
        (destination/(name+'.ui')).write_bytes(bake(name,image,rects))
    print(f'Prepared {len(names)} screen-space atlases in {destination}')

if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('ipa',type=Path)
    parser.add_argument('destination',type=Path)
    args=parser.parse_args()
    prepare(args.ipa,args.destination)
