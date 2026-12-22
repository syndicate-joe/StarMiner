# Copyright (C) 2026 StarMiner, https://github.com/ustarminer
# Written by SatSmith, https://github.com/satsmith
# SPDX-License-Identifier: GPL-3.0-only
"""Groups of the level "power": fan speed, target temperature and core voltage, inside the ranges of the web interface."""
import time

from device_client import Skip, after, asleep, hashing, mining, num


def needs_tuning(kit):
    info = kit.web.info() or {}
    if info.get('voltageTuningEnabled') is not True:
        raise Skip('this group needs a device with voltage tuning switched on')
    return info


def readings(info):
    return 'fan %.0f %%, %d rpm, chip %.1f C, core %d mV' % (
        num(info, 'fanspeed'), num(info, 'fanrpm'), num(info, 'temp'), num(info, 'coreVoltageActual'))


def tuned(kit, seconds=900):
    """Waits for a finished tuning run and a new accepted share."""
    base = num(kit.web.info(), 'sharesAccepted')
    return kit.follow(lambda i: i.get('voltageTuningEnabled') is True and num(i, 'vtStage') in (2, 3) and num(i, 'sharesAccepted') > base, seconds)


def tuning_off(kit, volts=None):
    """Switches the voltage tuning off and waits until the regulator is at the fixed setting."""
    reply = kit.web.patch({'voltageTuningEnabled': False})
    info, seconds = kit.follow(lambda i: i.get('voltageTuningEnabled') is False and num(i, 'vtStage') == 0 and hashing(i)
                               and (volts is None or abs(num(i, 'coreVoltageActual') - volts) <= 25), 60)
    return reply, info, seconds


def steady(kit, limit=180, window=60):
    """Mean fan setting and chip temperature of the last minute, once both are steady or the limit is reached."""
    began, samples = time.monotonic(), []
    while True:
        info = kit.web.info(timeout=5)
        if info is not None:
            samples.append((time.monotonic(), num(info, 'fanspeed'), num(info, 'temp')))
        recent = [s for s in samples if s[0] >= time.monotonic() - window] or [(0, 0.0, 0.0)]
        fans, temps = [s[1] for s in recent], [s[2] for s in recent]
        full = len(recent) >= 6 and recent[0][0] - samples[0][0] > 0
        if time.monotonic() - began >= limit or (full and max(temps) - min(temps) <= 1.2 and max(fans) - min(fans) <= 3):
            return sum(fans) / len(fans), sum(temps) / len(temps)
        time.sleep(6)


def steady_fan(kit, limit=45):
    """The status once three readings of the fan speed in a row agree within 3 %."""
    began, seen, info = time.monotonic(), [], {}
    while time.monotonic() - began < limit:
        info = kit.web.info(timeout=5) or info
        seen = (seen + [num(info, 'fanrpm')])[-3:]
        if len(seen) == 3 and min(seen) > 0 and max(seen) - min(seen) <= 0.03 * max(seen):
            break
        time.sleep(3)
    return info


def tuning(kit):
    """the fan follows the target temperature of the voltage tuning"""
    web = kit.web
    start = needs_tuning(kit)
    mark = kit.seconds_since_start()
    first = int(num(start, 'vtTargetTemp'))
    step = 3 if first == 63 else 4   # the firmware accepts 60 to 66
    up = first + step <= 66
    second = first + step if up else first - step
    fan_a, chip_a = steady(kit)
    try:
        reply = web.patch({'vtTargetTemp': second})
        time.sleep(20)
        fan_b, chip_b = steady(kit)
        moved = (fan_b <= fan_a - 2 or chip_b >= chip_a + 1.5) if up else (fan_b >= fan_a + 2 or chip_b <= chip_a - 1.5)
        lowest = up and fan_a <= num(start, 'minFanSpeed') + 1
        kit.check('target temperature %d -> %d C: the chip gets %s or the fan %s' % (
            first, second, 'warmer' if up else 'cooler', 'slows down' if up else 'speeds up'),
            '%s; chip %.1f -> %.1f C, fan %.0f -> %.0f %%' % (reply.brief(), chip_a, chip_b, fan_a, fan_b),
            True if reply.status == 200 and moved else (None if lowest else False))
    finally:
        reply = web.patch({'vtTargetTemp': first})
    time.sleep(20)
    fan_c, chip_c = steady(kit)
    back = (fan_c >= fan_b + 2 or chip_c <= chip_b - 1.5) if up else (fan_c <= fan_b - 2 or chip_c >= chip_b + 1.5)
    kit.check('target temperature back to %d C: the readings move back' % first,
              '%s; chip %.1f -> %.1f C, fan %.0f -> %.0f %%' % (reply.brief(), chip_b, chip_c, fan_b, fan_c), (reply.status == 200 and back) if moved else None)
    text, running = kit.no_restart_since(mark)
    kit.check('no restart during the group', text, running and hashing(web.info()))
    kit.check_settings(start)


def fan(kit):
    """with voltage tuning off: the fixed core voltage, the manual fan speed and the automatic fan"""
    web = kit.web
    start = needs_tuning(kit)
    fixed, target, lowest = num(start, 'coreVoltage'), num(start, 'temptarget'), num(start, 'minFanSpeed')
    try:
        reply, info, seconds = tuning_off(kit, fixed)
        kit.check('voltage tuning off: the core voltage is the fixed setting of %d mV' % fixed, '%s; %s, %s' % (reply.brief(), after(seconds), readings(info)),
                  reply.status == 200 and seconds is not None)
        speeds = {}
        for percent in (100, 40, 70):
            reply = web.patch({'autofanspeed': 0, 'manualFanSpeed': percent})
            _, seconds = kit.follow(lambda i: abs(num(i, 'fanspeed') - percent) <= 1, 45, pause=3)
            info = steady_fan(kit)
            speeds[percent] = num(info, 'fanrpm')
            right = {100: speeds[percent] > 0, 40: 0 < speeds[percent] < 0.85 * speeds[100],
                     70: speeds.get(40, 0) < speeds[percent] <= 1.02 * speeds[100]}[percent]
            kit.check('manual fan %d %%%s' % (percent, {100: '', 40: ': clearly slower than at 100 %', 70: ': between the two'}[percent]),
                      '%s; %s, %s' % (reply.brief(), after(seconds), readings(info)), reply.status == 200 and seconds is not None and right)
        reply = web.patch({'autofanspeed': 1})
        info, seconds = kit.follow(lambda i: num(i, 'fanspeed') < 65 and (
            abs(num(i, 'temp') - target) <= 2.5 or (num(i, 'fanspeed') <= lowest + 2 and num(i, 'temp') < target)), 300)
        kit.check('automatic fan: the chip is near the target of %d C, or below it at the lowest fan speed' % target,
                  '%s; %s, %s' % (reply.brief(), after(seconds), readings(info)), reply.status == 200 and seconds is not None)
    finally:
        first = web.patch({name: start.get(name) for name in ('autofanspeed', 'manualFanSpeed')})
        second = web.patch({'voltageTuningEnabled': True})
    info, seconds = tuned(kit)
    kit.check('fan settings back, voltage tuning on again: tuned voltage and a share', '%s; %s, %s' % (second.brief(), after(seconds), readings(info)),
              first.status == 200 and second.status == 200 and seconds is not None)
    kit.check_settings(start)


def minfan(kit):
    """the minimum fan speed, which the firmware reads when it starts, and the fan during sleep"""
    web, dev = kit.web, kit.service
    start = needs_tuning(kit)
    if dev.schedule() != []:
        raise Skip('this group needs a device without a stored schedule')
    stored = web.tuned_frequencies()
    try:
        reply = web.patch({'voltageTuningEnabled': False, 'autofanspeed': 1, 'minFanSpeed': 60})
        kit.check('voltage tuning off, automatic fan, minimum 60 %', reply.brief(), reply.status == 200)
        restarted = kit.restart('restart with the new minimum')
        if not restarted:
            return
        _, seconds = kit.follow(lambda i: hashing(i) and num(i, 'fanspeed') >= 59, 300)
        seen = []
        for _ in range(8):
            time.sleep(4)
            seen.append(num(web.info(), 'fanspeed'))
        kit.check('the automatic fan stays at 60 % or above', '%s, lowest of 8 readings %.0f %%' % (after(seconds), min(seen)),
                  seconds is not None and min(seen) >= 59)
        reply = dev.post('/api/v1/sleep')
        info, seconds = kit.follow(lambda i: asleep(i) and num(i, 'fanspeed') >= 99, 40, pause=2)
        kit.check('sleep: the fan first runs at full speed', '%s; %s, %s' % (reply.brief(), after(seconds), readings(info)),
                  reply.code == 0 and seconds is not None)
        info, seconds = kit.follow(lambda i: asleep(i) and abs(num(i, 'fanspeed') - 60) <= 1, 120, pause=3)
        kit.check('sleep: then the fan runs at the minimum', '%s, %s' % (after(seconds), readings(info)), seconds is not None)
        reply = web.patch({'minFanSpeed': 45})
        info, seconds = kit.follow(lambda i: asleep(i) and abs(num(i, 'fanspeed') - 45) <= 1, 40, pause=3)
        kit.check('sleep: a new minimum of 45 % applies at once', '%s; %s, %s' % (reply.brief(), after(seconds), readings(info)),
                  reply.status == 200 and seconds is not None)
    finally:
        reply = web.patch({name: start.get(name) for name in ('voltageTuningEnabled', 'autofanspeed', 'minFanSpeed')})
        kit.check('settings back', reply.brief(), reply.status == 200)
        mark = kit.seconds_since_start()
        reply = dev.post('/api/v1/power_on')
        info, seconds = kit.wait_restart(mark)
        kit.check('power_on: the device restarts', '%s; answers again after %d s' % (reply.brief(), seconds), reply.code == 0 and bool(info))
    info, seconds = kit.follow(lambda i: mining(i) and num(i, 'vtStage') in (2, 3) and num(i, 'fanspeed') < 59, 900)
    kit.check('voltage tuning on again: a share, and the fan below 60 %', '%s, %s' % (after(seconds), readings(info)), seconds is not None)
    kit.check('the stored tuning results as before', '%d entries' % len(stored), web.tuned_frequencies() == stored)
    kit.check_settings(start)


def voltage(kit):
    """the fixed core voltage: 50 mV down and back, with voltage tuning off"""
    web = kit.web
    start = needs_tuning(kit)
    first = int(num(start, 'coreVoltage'))
    lower = first - 50
    if lower < 1050:
        raise Skip('this group needs a fixed core voltage setting of 1100 mV or more')

    def reaches(millivolts):
        reply = web.patch({'coreVoltage': millivolts})
        info, seconds = kit.follow(lambda i: abs(num(i, 'coreVoltageActual') - millivolts) <= 15 and hashing(i), 60, pause=4)
        kit.check('fixed core voltage %d mV: the regulator follows' % millivolts, '%s; %s, measured %d mV, %.1f W' % (
            reply.brief(), after(seconds), num(info, 'coreVoltageActual'), num(info, 'power')), reply.status == 200 and seconds is not None)
    try:
        reply, info, seconds = tuning_off(kit)
        kit.check('voltage tuning off', '%s; %s, measured %d mV' % (reply.brief(), after(seconds), num(info, 'coreVoltageActual')),
                  reply.status == 200 and seconds is not None)
        time.sleep(12)
        reaches(lower)
        base = num(web.info(), 'sharesAccepted')
        info, seconds = kit.follow(lambda i: num(i, 'sharesAccepted') > base and abs(num(i, 'coreVoltageActual') - lower) <= 15, 300)
        kit.check('the device mines at the lower voltage', '%s, %.0f GH/s, %.1f W' % (after(seconds), num(info, 'hashRate'), num(info, 'power')),
                  seconds is not None)
        reaches(first)
    finally:
        one = web.patch({'coreVoltage': start.get('coreVoltage')})
        two = web.patch({'voltageTuningEnabled': True})
    info, seconds = tuned(kit, 1200)
    kit.check('voltage tuning on again: tuned voltage and a share', '%s; %s, measured %d mV' % (two.brief(), after(seconds), num(info, 'coreVoltageActual')),
              one.status == 200 and two.status == 200 and seconds is not None)
    kit.check_settings(start)


GROUPS = {'tuning': tuning, 'fan': fan, 'minfan': minfan, 'voltage': voltage}
