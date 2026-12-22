# Copyright (C) 2026 StarMiner, https://github.com/ustarminer
# Written by SatSmith, https://github.com/satsmith
# SPDX-License-Identifier: GPL-3.0-only
"""Groups of the level "update": files from your own build are installed through the web interface.

They need the two files of the build that the device should run (see BUILD.md): the application, given with
--firmware, and the web files, given with --www.
"""
import os

from device_client import Skip, after, mining, num, same_settings

WWW_PARTITION = 0x300000
SLOTS = {'factory': 'ota_0', 'ota_0': 'ota_1', 'ota_1': 'ota_0'}


def application(path):
    """Reads an application image. Returns (bytes, version). Refuses a file that is not esp-miner for the ESP32-S3."""
    with open(path, 'rb') as handle:
        data = handle.read()

    def text(offset):
        return data[offset:offset + 32].split(b'\0')[0].decode('ascii', 'replace')
    if len(data) < 0x120 or data[0] != 0xE9 or data[12] != 9 or data[0x20:0x24] != b'\x32\x54\xcd\xab' or text(0x50) != 'esp-miner':
        raise ValueError('%s is not an application image of esp-miner for the ESP32-S3' % path)
    return data, text(0x30)


def web_files(path):
    with open(path, 'rb') as handle:
        data = handle.read()
    if len(data) > WWW_PARTITION or b'index.html' not in data:
        raise ValueError('%s is not an image of the web files' % path)
    return data


def upload(kit, path, data):
    """Uploads and waits for the restart that follows. Returns (reply, status after the restart, seconds)."""
    mark = kit.seconds_since_start()
    reply = kit.web.call('POST', path, raw=data, timeout=900 if kit.emulator else 240)
    info, seconds = kit.wait_restart(mark)
    return reply, info or {}, seconds


def update(kit):
    """the application: refused uploads, then an update that goes to the other slot"""
    web = kit.web
    if 'firmware' not in kit.files:
        raise Skip('this group needs --firmware with the application image of your build')
    firmware, version = kit.files['firmware']
    start = web.info() or {}
    running = start.get('runningPartition')
    mark = kit.seconds_since_start()
    reply = web.declare('/api/system/OTAWWW', WWW_PARTITION + 1, start=b'\xff' * 512)
    kit.check('web files larger than the partition are refused', reply.brief(), reply.status == 400 and web.call('GET', '/').status == 200)
    for path in ('/api/system/OTAWWW', '/api/system/OTA'):
        reply = web.declare(path, 0)
        kit.check('an empty upload to %s is refused' % path, reply.brief(), reply.status == 400)
    text, up = kit.no_restart_since(mark)
    kit.check('no restart after these uploads', text, up)

    damaged = bytearray(firmware)
    middle = len(damaged) // 2
    damaged[middle:middle + 64] = bytes(b ^ 0xFF for b in damaged[middle:middle + 64])
    for title, data in (('a file that is not a firmware image', b'\x00' + os.urandom(199999)),
                        ('a firmware image with 64 changed bytes', bytes(damaged))):
        reply, info, seconds = upload(kit, '/api/system/OTA', data)
        kit.check('%s is refused; the device starts its old firmware' % title, '%s; answers again after %d s, %s from %s' % (
            reply.brief(), seconds, info.get('version'), info.get('runningPartition')),
            reply.status != 200 and info.get('version') == start.get('version') and info.get('runningPartition') == running)

    reply, info, seconds = upload(kit, '/api/system/OTA', firmware)
    kit.check('the firmware of your build is installed in the other slot', '%s; answers again after %d s, %s, %s -> %s' % (
        reply.brief(), seconds, info.get('version'), running, info.get('runningPartition')),
        reply.status == 200 and info.get('version') == version and info.get('runningPartition') == SLOTS.get(running))
    kit.check_settings(start, 'all settings survived the update')
    info, seconds = kit.follow_chip(mining, 900)
    kit.board_check('mining resumes', '%s, %.0f GH/s, %d accepted' % (
        after(seconds), num(info, 'hashRate'), num(info, 'sharesAccepted')), seconds is not None)


def recovery(kit):
    """the web files: a web partition without files, the recovery page, then the web files of your build"""
    web = kit.web
    if 'www' not in kit.files:
        raise Skip('this group needs --www with the web files of your build')
    start = web.info() or {}
    reply, info, seconds = upload(kit, '/api/system/OTAWWW', b'\xff' * 4096)
    kit.check('the web partition is overwritten with 4 kB that hold no files', '%s; answers again after %d s' % (reply.brief(), seconds),
              reply.status == 200 and bool(info))
    try:
        pages = [web.call('GET', path) for path in ('/', '/any/other/page')]
        kit.check('every page now shows the recovery page', ', '.join(p.brief() for p in pages), all('AxeOS Recovery' in p.text() for p in pages))
        now = web.info() or {}
        kit.check('the status works without the web files', 'version %s' % now.get('version'), bool(now) and now.get('version') == start.get('version'))
    finally:
        reply, info, seconds = upload(kit, '/api/system/OTAWWW', kit.files['www'])
        kit.check('the web files of your build are uploaded', '%s; answers again after %d s' % (reply.brief(), seconds), reply.status == 200 and bool(info))
    page = web.call('GET', '/')
    kit.check('the web interface is back', '%s, %d bytes, version %s' % (page.brief(), len(page.data), info.get('axeOSVersion')),
              page.status == 200 and 'AxeOS Recovery' not in page.text() and info.get('axeOSVersion') == info.get('version'))
    kit.check('all settings survived', 'same' if same_settings(info, start) else 'DIFFERENT', same_settings(info, start))


GROUPS = {'update': update, 'recovery': recovery}
