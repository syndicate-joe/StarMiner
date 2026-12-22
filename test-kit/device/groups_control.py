# Copyright (C) 2026 StarMiner, https://github.com/ustarminer
# Written by SatSmith, https://github.com/satsmith
# SPDX-License-Identifier: GPL-3.0-only
"""Groups of the level "control": the device restarts, sleeps, follows a schedule or loses its pools for a while."""
import socket
import threading
import time

from device_client import Skip, after, asleep, hashing, mining, num, same, same_settings


def slot(on, off):
    """A schedule entry from two times of the day, given in seconds."""
    on, off = int(on) % 86400, int(off) % 86400
    return {'on_hour': on // 3600, 'on_min': on % 3600 // 60, 'on_sec': on % 60,
            'off_hour': off // 3600, 'off_min': off % 3600 // 60, 'off_sec': off % 60}


def work_mode(kit):
    return kit.service.config('work_mode').get('work_mode')


def needs_empty_schedule(kit):
    if kit.service.schedule() != []:
        raise Skip('this group needs a device without a stored schedule')


def clear_schedule(kit, zone):
    """Removes the schedule of the test and sets the time zone back. Returns True when both read back right."""
    kit.service.wait_ready()
    kit.service.post('/api/v1/scheduled', {'scheduleds': []})
    kit.service.post('/api/v1/time_set', {'TimeArea': zone})
    return kit.service.schedule() == [] and same(work_mode(kit), 0) and kit.service.zone() == zone


def set_schedule(kit, on, off):
    return kit.service.post('/api/v1/scheduled', {'scheduleds': [slot(on, off)]})


def again(kit, title='the chip hashes again'):
    info, seconds = kit.follow_chip(hashing, 600)
    kit.board_check(title, '%s, %.0f GH/s' % (after(seconds), num(info, 'hashRate')), seconds is not None)


def restart(kit):
    """a restart through the web interface: settings survive, Wi-Fi comes back, mining resumes"""
    before = kit.web.info() or {}
    mark = kit.seconds_since_start()
    reply = kit.web.call('POST', '/api/system/restart')
    kit.check('POST /api/system/restart', reply.brief(), reply.status == 200)
    info, seconds = kit.wait_restart(mark)
    kit.check('the device answers again', 'after %d s, reason "%s"' % (seconds, (info or {}).get('resetReason')),
              bool(info) and 'esp_restart' in str(info.get('resetReason')))
    if not info:
        return
    kit.check('the same version from the same partition', '%s from %s' % (info.get('version'), info.get('runningPartition')),
              all(info.get(k) == before.get(k) for k in ('version', 'runningPartition')))
    kit.check_settings(before, 'all settings survived the restart')
    kit.board_check('Wi-Fi joined again with the stored password', info.get('wifiStatus'), info.get('wifiStatus') == 'Connected!')
    kit.check('the local service listens again', 'port %d' % kit.service.port, kit.service.wait_ready())
    info, seconds = kit.follow_chip(mining, 900)
    kit.board_check('mining resumes: hash rate and an accepted share', '%s, %.0f GH/s, %d accepted' % (
        after(seconds), num(info, 'hashRate'), num(info, 'sharesAccepted')), seconds is not None)


def sleep(kit):
    """sleep, power on, power off, power restart and reboot through the local service"""
    needs_empty_schedule(kit)
    dev = kit.service
    start = kit.web.info() or {}

    def goes_to_sleep(command):
        reply = dev.post('/api/v1/' + command)
        info, seconds = kit.follow(kit.asleep, 90)
        kit.check('%s: the chip is switched off, the device still answers' % command, '%s; %s, %.1f W' % (
            reply.brief(), after(seconds), num(info, 'power')), reply.code == 0 and seconds is not None)

    def starts(path):
        mark = kit.seconds_since_start()
        reply = dev.post(path)
        info, seconds = kit.wait_restart(mark)
        kit.check('%s: the device restarts' % path.split('/')[-1], '%s; answers again after %d s' % (reply.brief(), seconds), reply.code == 0 and bool(info))

    goes_to_sleep('sleep')
    mark = kit.seconds_since_start()
    time.sleep(10)
    info = kit.web.info()
    text, running = kit.no_restart_since(mark)
    kit.check('it stays asleep without a restart', '%.1f W, %s' % (num(info, 'power'), text), kit.asleep(info) and running)
    starts('/api/v1/power_on')
    info, seconds = kit.follow_chip(mining, 900)
    kit.board_check('hash rate and an accepted share', '%s, %.0f GH/s' % (after(seconds), num(info, 'hashRate')), seconds is not None)
    goes_to_sleep('power_off')
    starts('/api/v1/power_restart')
    again(kit)
    starts('/local/miner/reboot')
    again(kit)
    kit.check_settings(start)


def schedule(kit):
    """a mining schedule: the device sleeps outside the window and starts by itself inside it"""
    needs_empty_schedule(kit)
    dev = kit.service
    start = kit.web.info() or {}
    zone = dev.zone()
    cleared = False
    dev.post('/api/v1/time_set', {'TimeArea': 'UTC'})
    now = int(time.time()) % 86400
    now -= now % 60
    try:
        reply = set_schedule(kit, now + 7200, now + 10800)
        kit.check('a window two hours from now is stored', reply.brief(), reply.status == 200 and dev.schedule() == [slot(now + 7200, now + 10800)])
        kit.check('the work mode is 1 (scheduled)', work_mode(kit), same(work_mode(kit), 1))
        info, seconds = kit.follow(asleep, 150)
        kit.check('outside the window the device sleeps', '%s, %.1f W' % (after(seconds), num(info, 'power')), seconds is not None)
        mark = kit.seconds_since_start()
        reply = set_schedule(kit, now - 3600, now + 7200)
        info, seconds = kit.wait_restart(mark, 120)
        kit.check('inside the window the device starts by itself', '%s; answers again after %d s' % (reply.brief(), seconds), bool(info))
        again(kit)
    finally:
        cleared = clear_schedule(kit, zone)
    kit.check('an empty list clears the schedule; the work mode is 0 again', 'as before' if cleared else 'DIFFERENT', cleared)
    time.sleep(40)
    info = kit.web.info()
    kit.check('without a schedule the device keeps hashing', '%.0f GH/s, %.1f W' % (num(info, 'hashRate'), num(info, 'power')),
              hashing(info) and not asleep(info))
    kit.check_settings(start)


def edges(kit):
    """a window that ends, then a window that begins, while the group watches"""
    needs_empty_schedule(kit)
    dev = kit.service
    start = kit.web.info() or {}
    zone = dev.zone()
    cleared = False
    lead = 75
    dev.post('/api/v1/time_set', {'TimeArea': 'UTC'})
    try:
        now, began = int(time.time()), time.monotonic()
        reply = set_schedule(kit, now - 3600, now + lead)
        kit.check('a window that ends in %d s is stored' % lead, reply.brief(), reply.status == 200)
        time.sleep(25)
        info = kit.web.info()
        kit.check('before the end of the window the device runs', '%.0f GH/s' % num(info, 'hashRate'), hashing(info) and not asleep(info))
        info, seconds = kit.follow(asleep, 200)
        at = time.monotonic() - began
        kit.check('at the end of the window the device goes to sleep', 'asleep %.0f s after the command' % at,
                  seconds is not None and lead - 10 <= at <= lead + 45)
        mark = kit.seconds_since_start()
        now, began = int(time.time()), time.monotonic()
        reply = set_schedule(kit, now + lead, now + 10800)
        kit.check('a window that begins in %d s is stored' % lead, reply.brief(), reply.status == 200)
        time.sleep(25)
        info = kit.web.info()
        text, running = kit.no_restart_since(mark)
        kit.check('before the start of the window the device stays asleep', '%.1f W, %s' % (num(info, 'power'), text), asleep(info) and running)
        info, _ = kit.wait_restart(mark)
        at = time.monotonic() - began
        kit.check('at the start of the window the device starts by itself', 'answers %.0f s after the command' % at,
                  bool(info) and lead - 10 <= at <= lead + 60)
        again(kit)
    finally:
        cleared = clear_schedule(kit, zone)
    kit.check('schedule cleared; the work mode is 0 again', 'as before' if cleared else 'DIFFERENT', cleared)
    kit.check_settings(start)


def zone(kit):
    """the schedule follows the time zone setting"""
    needs_empty_schedule(kit)
    dev = kit.service
    start = kit.web.info() or {}
    old = dev.zone()
    cleared = False
    try:
        reply = dev.post('/api/v1/time_set', {'TimeArea': 'UTC+8'})
        kit.check('the time zone is set to UTC+8', reply.brief(), dev.zone() == 'UTC+8')
        time.sleep(12)   # the firmware reads the time zone at an interval of 10 s
        utc = int(time.time())
        local = utc + 8 * 3600
        mark = kit.seconds_since_start()
        reply = set_schedule(kit, local - 3600, local + 7200)
        time.sleep(30)
        info = kit.web.info()
        text, running = kit.no_restart_since(mark)
        kit.check('a window around the local time: the device keeps running', '%s; %.0f GH/s, %s' % (reply.brief(), num(info, 'hashRate'), text),
                  hashing(info) and not asleep(info) and running)
        reply = set_schedule(kit, utc - 3600, utc + 7200)
        info, seconds = kit.follow(asleep, 120)
        kit.check('a window around the UTC time: the device sleeps', '%s; %s, %.1f W' % (reply.brief(), after(seconds), num(info, 'power')),
                  seconds is not None)
        mark = kit.seconds_since_start()
        reply = set_schedule(kit, local - 3600, local + 7200)
        info, seconds = kit.wait_restart(mark, 120)
        kit.check('a window around the local time again: the device starts', '%s; answers again after %d s' % (reply.brief(), seconds), bool(info))
        again(kit)
    finally:
        cleared = clear_schedule(kit, old)
    kit.check('schedule cleared, time zone set back', 'as before' if cleared else 'DIFFERENT', cleared)
    time.sleep(12)
    info = kit.web.info()
    kit.check('the device runs; all settings as before the group', '%.0f GH/s' % num(info, 'hashRate'),
              hashing(info) and same_settings(info, start))


def fallback(kit):
    """with a main pool that cannot be reached the device mines on the fallback pool"""
    web = kit.web
    start = web.info() or {}
    if start.get('isUsingFallbackStratum') or not start.get('fallbackStratumURL'):
        raise Skip('this group needs a device that mines on its main pool and has a fallback pool')
    try:
        reply = web.patch({'stratumURL': 'pool.invalid'})
        kit.check('the main pool is set to a name that does not exist', reply.brief(), reply.status == 200)
        kit.restart('restart with this main pool')
        info, seconds = kit.follow(lambda i: bool(i.get('isUsingFallbackStratum')) and hashing(i), 900)
        kit.check('the device changes to the fallback pool and hashes', '%s, %.0f GH/s' % (after(seconds), num(info, 'hashRate')), seconds is not None)
    finally:
        reply = web.patch({'stratumURL': start.get('stratumURL')})
        kit.check('the main pool is set back', reply.brief(), reply.status == 200)
        kit.restart('restart with the main pool')
    info, seconds = kit.follow(lambda i: not i.get('isUsingFallbackStratum') and mining(i), 900)
    kit.check('the device mines on the main pool again', '%s, %d accepted' % (after(seconds), num(info, 'sharesAccepted')), seconds is not None)
    kit.check_settings(start)


def active_codes(info):
    return sorted(key for item in info.get('error-code') or [] if isinstance(item, dict) for key in item if key.isdigit())


def codes(kit):
    """the status codes: none while the device mines, 35002 when no pool can be reached"""
    web = kit.web
    start = web.info() or {}
    info, seconds = kit.follow(lambda i: mining(i) and not active_codes(i), 420)
    kit.check('while the device mines, no code is active', '%s, %s' % (after(seconds), active_codes(info) or 'none'), seconds is not None)
    try:
        reply = web.patch({'stratumURL': 'pool.invalid', 'fallbackStratumURL': 'fallback.invalid'})
        kit.check('both pools are set to names that do not exist', reply.brief(), reply.status == 200)
        kit.restart('restart with these pools')
        info, seconds = kit.follow(lambda i: '35002' in active_codes(i), 240)
        kit.check('the device reports the code 35002 (pool connect failed)', '%s, %s' % (after(seconds), active_codes(info) or 'none'),
                  seconds is not None)
    finally:
        reply = web.patch({name: start.get(name) for name in ('stratumURL', 'fallbackStratumURL')})
        kit.check('the pools are set back', reply.brief(), reply.status == 200)
        kit.restart('restart with the first pools')
    info, seconds = kit.follow(lambda i: mining(i) and '35002' not in active_codes(i), 600)
    kit.check('the device mines again and the code is gone', '%s, %d accepted' % (after(seconds), num(info, 'sharesAccepted')), seconds is not None)
    kit.check_settings(start)


def load(kit):
    """many requests at the same time"""
    start = kit.web.info() or {}
    mark = kit.seconds_since_start()

    def together(count, request):
        """Like a browser, everybody asks a second time when the connection was closed without an answer."""
        replies = []
        threads = [threading.Thread(target=lambda: replies.append(request().status or request().status)) for _ in range(count)]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
        return replies.count(200)
    good = together(16, lambda: kit.web.call('GET', '/api/system/info', timeout=20))
    kit.check('16 status requests at the same time', '%d answered' % good, good == 16)
    good = together(12, lambda: kit.service.get('/api/v1/heart'))
    kit.check('12 connections to the local service at the same time', '%d answered' % good, good == 12)
    good = sum(1 for _ in range(100) if kit.web.call('GET', '/api/system/asic', timeout=10).status == 200)
    kit.check('100 web requests one after another', '%d answered' % good, good == 100)
    held = []
    try:
        for _ in range(8):
            held.append(socket.create_connection((kit.web.address, kit.web.port), timeout=4))
        answered = kit.web.info() is not None
    finally:
        for sock in held:
            sock.close()
    kit.check('the status answers while 8 idle connections are open', 'yes' if answered else 'no', answered)
    time.sleep(2)
    now = kit.web.info() or {}
    text, running = kit.no_restart_since(mark)
    kit.check('no restart, free memory about the same', '%s, %.2f -> %.2f MB' % (text, num(start, 'freeHeap') / 1e6, num(now, 'freeHeap') / 1e6),
              running and num(now, 'freeHeap') > 0.8 * num(start, 'freeHeap'))


GROUPS = {'restart': restart, 'sleep': sleep, 'schedule': schedule, 'edges': edges, 'zone': zone,
          'fallback': fallback, 'codes': codes, 'load': load}
