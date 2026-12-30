#!/usr/bin/env python3
"""Makes the library of live_library_e2e.py with ffmpeg: make_live_library.py DIR

About 1.5 GB and three minutes: 265 films, a collection's titles, a series with
specials and a double episode, three albums, a 25-minute song and an audiobook.
"""

import json
import random
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from xml.sax.saxutils import escape

ADJ = 'Amber Brisk Cobalt Dusty Eager Faded Gilded Hollow Ivory Jagged Kindred Lunar Mellow'.split()
NOUN = ('Anchor Beacon Canyon Drifter Ember Falcon Garden Harvest Island Journal Kettle Lantern Meadow Needle '
        'Orchard Parade Quarry Ribbon Saddle Tunnel').split()
PERSON = 'Marta Ellingsworth'


def ff(*args):
    subprocess.run(['ffmpeg', '-nostdin', '-hide_banner', '-loglevel', 'error', '-y', *map(str, args)], check=True)


def nfo(path, title, year, actors=(), tmdb=None):
    rows = ''.join(f'<actor><name>{escape(a)}</name><role>Self</role><type>Actor</type></actor>' for a in actors)
    unique = f'<uniqueid type="tmdb" default="true">{tmdb}</uniqueid><tmdbid>{tmdb}</tmdbid>' if tmdb else ''
    path.write_text(f'<?xml version="1.0" encoding="utf-8"?>\n<movie><title>{escape(title)}</title><year>{year}</year>'
                    f'<premiered>{year}-06-01</premiered>{unique}{rows}</movie>\n', encoding='utf-8')


def main():
    out = Path(sys.argv[1])
    films, music, tv, books = out / 'films', out / 'music', out / 'tv', out / 'books'
    for d in (films, music, tv, books):
        d.mkdir(parents=True, exist_ok=True)
    sample = out / 'sample.mkv'
    ff('-f', 'lavfi', '-i', 'testsrc2=size=160x90:rate=12:duration=6', '-f', 'lavfi', '-i', 'sine=frequency=300:duration=6',
       '-af', 'volume=0.02', '-c:v', 'libx264', '-preset', 'ultrafast', '-g', 12, '-c:a', 'aac', '-shortest', sample)
    names = [f'{a} {n}' for a in ADJ for n in NOUN]
    rng = random.Random(393)
    shelf = rng.sample(names, 130)
    years = list(range(1890, 2020))
    rng.shuffle(years)
    year = dict(zip(shelf, years))
    index = {'shelf': [[t, year[t]] for t in shelf], 'all': sorted(names)}

    def film(title):
        y = year.get(title, 1900 + names.index(title) % 100)
        d = films / f'{title} ({y})'
        d.mkdir(exist_ok=True)
        ff('-i', sample, '-c', 'copy', '-metadata', f'comment={title}', d / f'{title} ({y}).mkv')
        nfo(d / f'{title} ({y}).nfo', title, y)
    with ThreadPoolExecutor(4) as pool:
        list(pool.map(film, names))

    # Films of the person: two that both servers have, one more on each.
    for place, titles in (('films', (('Northern Verdict', 1998, 990001), ('Paper Harbour', 2004, 990002))),
                          ('films-a', (('Quiet Ledger', 2010, 990003),)), ('films-b', (('Second Tide', 2012, 990004),))):
        for title, y, tmdb in titles:
            d = out / place / f'{title} ({y})'
            d.mkdir(parents=True, exist_ok=True)
            ff('-i', sample, '-c', 'copy', '-metadata', f'comment={title}', d / f'{title} ({y}).mkv')
            nfo(d / f'{title} ({y}).nfo', title, y, (PERSON,), tmdb)

    # Two versions of one film: different cuts, 1080p H.264 and 4K HEVC HDR10.
    d = films / 'Twin Cuts (2015)'
    d.mkdir(exist_ok=True)
    langs = ('-metadata:s:a:0', 'language=eng')
    ff('-f', 'lavfi', '-i', 'testsrc2=size=1920x1080:rate=4:duration=600', '-f', 'lavfi', '-i', 'sine=frequency=220:duration=600',
       '-af', 'volume=0.02', '-c:v', 'libx264', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p', '-g', 8, '-b:v', '900k', '-maxrate', '1000k', '-bufsize', '1000k',
       '-c:a', 'aac', '-b:a', '96k', *langs, d / 'Twin Cuts (2015) - 1080p.mkv')
    ff('-f', 'lavfi', '-i', 'testsrc2=size=3840x2160:rate=2:duration=720,noise=alls=70:allf=t', '-f', 'lavfi', '-i', 'sine=frequency=330:duration=720',
       '-af', 'volume=0.02', '-c:v', 'libx265', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p10le', '-b:v', '12000k',
       '-x265-params', 'log-level=error:pools=4:keyint=4:vbv-maxrate=16000:vbv-bufsize=32000:hdr10=1:repeat-headers=1:colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc:'
       'master-display=G(13250,34500)B(7500,3000)R(34000,16000)WP(15635,16450)L(10000000,50):max-cll=1000,400',
       '-color_primaries', 'bt2020', '-color_trc', 'smpte2084', '-colorspace', 'bt2020nc', '-c:a', 'aac', '-b:a', '96k', *langs,
       d / 'Twin Cuts (2015) - 2160p.mkv')
    # One cut in three files: over a limit only the English 1080p one may stand in for the 4K one.
    d = films / 'Equal Measure (2016)'
    d.mkdir(exist_ok=True)
    for name, language, size, encode in (
            ('2160p', 'eng', '3840x2160', ('-vf', 'noise=alls=70:allf=t', '-c:v', 'libx264', '-preset', 'ultrafast', '-b:v', '14000k', '-maxrate', '16000k', '-bufsize', '16000k')),
            ('1080p deutsch', 'ger', '1920x1080', ('-c:v', 'libx264', '-preset', 'ultrafast', '-b:v', '1500k')),
            ('1080p english', 'eng', '1920x1080', ('-c:v', 'libx264', '-preset', 'ultrafast', '-b:v', '900k'))):
        ff('-f', 'lavfi', '-i', f'testsrc2=size={size}:rate=4:duration=60', '-f', 'lavfi', '-i', 'sine=frequency=270:duration=60',
           '-af', 'volume=0.02', *encode, '-pix_fmt', 'yuv420p', '-g', 8, '-c:a', 'aac', '-metadata:s:a:0', f'language={language}',
           d / f'Equal Measure (2016) - {name}.mkv')
    # Long enough for a place on every server, and for a skip that is no play.
    d = films / 'Long Harbor (2001)'
    d.mkdir(exist_ok=True)
    ff('-f', 'lavfi', '-i', 'testsrc2=size=640x360:rate=8:duration=420', '-f', 'lavfi', '-i', 'sine=frequency=250:duration=420',
       '-af', 'volume=0.02', '-c:v', 'libx264', '-preset', 'ultrafast', '-g', 16, '-b:v', '500k', '-c:a', 'aac', *langs,
       d / 'Long Harbor (2001).mkv')

    show = tv / 'Harbour Lights (2018)'
    for folder, files in (('Specials', ('S00E01', 'S00E02')), ('Season 01', ('S01E01-E02', 'S01E03', 'S01E04'))):
        (show / folder).mkdir(parents=True, exist_ok=True)
        for code in files:
            ff('-i', sample, '-c', 'copy', '-metadata', f'comment={code}', show / folder / f'Harbour Lights (2018) - {code}.mkv')

    def song(path, seconds, tags, source=None, args=('-c:a', 'flac')):
        path.parent.mkdir(parents=True, exist_ok=True)
        meta = [x for k, v in tags.items() for x in ('-metadata', f'{k}={v}')]
        source = source or f'sine=frequency={200 + 10 * int(tags.get("track", "1").split("/")[0])}:sample_rate=22050:duration={seconds},volume=0.02'
        ff('-f', 'lavfi', '-i', source, *args, *meta, path)

    # Track titles run against their numbers, so an alphabetical list shows.
    twelve = 'Zinc Yarrow Willow Velvet Umber Thistle Saffron Russet Quartz Pewter Ochre Nickel'.split()
    for i, title in enumerate(twelve, 1):
        long = 240 if i in (1, 2) else 45
        song(music / 'Vera Quill' / 'Twelve Metals' / f'{i:02} {title}.flac', long,
             {'title': title, 'album': 'Twelve Metals', 'album_artist': 'Vera Quill', 'track': f'{i}/12', 'date': '2003',
              'artist': 'Vera Quill;Otto Lindqvist' if i == 5 else 'Vera Quill'})
    with ThreadPoolExecutor(4) as pool:
        list(pool.map(lambda i: song(music / 'Otto Lindqvist' / 'Hundred and Twenty' / f'{1 + i // 60}-{1 + i % 60:02} Piece {119 - i:03}.flac', 20,
                                     {'title': f'Piece {119 - i:03}', 'album': 'Hundred and Twenty', 'album_artist': 'Otto Lindqvist',
                                      'artist': 'Otto Lindqvist', 'track': str(1 + i % 60), 'disc': str(1 + i // 60), 'date': '2011'}), range(120)))
    song(music / 'Vera Quill' / 'Loud Room' / '01 Static Wall.flac', 270,
         {'title': 'Static Wall', 'album': 'Loud Room', 'album_artist': 'Vera Quill', 'artist': 'Vera Quill', 'track': '1/1', 'date': '2008'},
         'anoisesrc=r=192000:a=0.05:c=white:d=270,aformat=channel_layouts=mono,pan=stereo|c0=c0|c1=-0.7*c0',
         ('-c:a', 'flac', '-sample_fmt', 's32'))
    song(music / 'Vera Quill' / 'Night Set' / '01 Night Set.flac', 1500,
         {'title': 'Night Set', 'album': 'Night Set', 'album_artist': 'Vera Quill', 'artist': 'Vera Quill', 'track': '1/1', 'date': '2016'})
    for i in (1, 2):
        song(books / 'Ada Fenwick' / 'The Long Shore' / f'The Long Shore - Part {i}.m4b', 1320,
             {'title': f'The Long Shore - Part {i}', 'album': 'The Long Shore', 'album_artist': 'Ada Fenwick', 'artist': 'Ada Fenwick',
              'track': f'{i}/2', 'date': '1999', 'genre': 'Audiobook'}, args=('-c:a', 'aac', '-b:a', '32k', '-f', 'mp4'))
    sample.unlink(missing_ok=True)
    (out / 'index.json').write_text(json.dumps(index, indent=1))


if __name__ == '__main__':
    main()
