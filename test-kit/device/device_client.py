# Copyright (C) 2026 StarMiner, https://github.com/ustarminer
# Written by SatSmith, https://github.com/satsmith
# SPDX-License-Identifier: GPL-3.0-only
"""Clients for the two network services of the firmware, and the helpers that the checks share.

Web      the web server on port 80 (routes under /api/system and /api/v1)
Service  the local TCP service on port 10800 (routes under /api/v1 and /local)
Kit      both clients, the table of results, and the helpers that wait for a state of the device

The device can also be the firmware in the emulator (see ../emulator/firmware.sh). It has no mining chip, no
sensors, no fan, no display and no radio, so checks that need one of them are skipped there.

Only the Python standard library is used.
"""
import gzip
import hashlib
import http.client
import ipaddress
import json
import re
import socket
import time

MASK = '*****'   # the placeholder that the firmware returns instead of a stored password

# The settings that the checks compare before and after a group. The network name is compared, never written.
SETTINGS = ('autofanspeed', 'coreVoltage', 'display', 'displayTimeout', 'fallbackStratumPort', 'fallbackStratumURL',
            'fallbackStratumUser', 'fallbackStratumSuggestedDifficulty', 'fallbackStratumExtranonceSubscribe',
            'fallbackStratumTLS', 'fallbackStratumCoinType', 'frequency', 'hostname', 'invertscreen', 'manualFanSpeed',
            'minFanSpeed', 'overclockEnabled', 'rotation', 'ssid', 'statsFrequency', 'stratumPort',
            'stratumSuggestedDifficulty', 'stratumExtranonceSubscribe', 'stratumTLS', 'stratumCoinType', 'stratumURL',
            'stratumUser', 'temptarget', 'voltageTuningEnabled', 'vtEvalSec', 'vtMaxVoltageMv', 'vtMinVoltageMv',
            'vtSearchDirection', 'vtTargetTemp', 'vtWarmupSec')

_NETWORKS = [ipaddress.ip_network(n) for n in ('10.0.0.0/8', '172.16.0.0/12', '192.168.0.0/16', '127.0.0.0/8')]
_HIDE = ((re.compile(r'\b(?:[0-9a-f]{2}[:-]){5}[0-9a-f]{2}\b', re.I), '<mac>'),
         (re.compile(r'\b(?:\d{1,3}\.){3}\d{1,3}\b'), '<address>'),
         (re.compile(r'\b(?:bc1[a-z0-9]{20,}|[13][a-km-zA-HJ-NP-Z1-9]{25,34})\b'), '<account>'),
         (re.compile(r'\b[a-z0-9-]+(?:\.[a-z0-9-]+)*\.(?:com|net|org|io|local|lan)\b', re.I), '<name>'))


def local_address(text):
    """Accepts an IPv4 address of a private range or of this computer, so that no request leaves the local network."""
    try:
        address = ipaddress.ip_address(text)
    except ValueError:
        raise ValueError('not an IP address')
    if address.version != 4 or not any(address in network for network in _NETWORKS):
        raise ValueError('not an address of a private IPv4 range')
    return str(address)


def hide(text):
    """Masks addresses, server names and pool accounts, so that a table of results can be passed on."""
    for pattern, word in _HIDE:
        text = pattern.sub(word, text)
    return text


def num(data, key):
    try:
        return float((data or {}).get(key) or 0)
    except (TypeError, ValueError):
        return 0.0


def same(a, b):
    if isinstance(a, str) or isinstance(b, str):
        return a == b
    try:
        return float(a) == float(b)
    except (TypeError, ValueError):
        return a == b


def digest(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True).encode('utf-8')).hexdigest()


def settings_of(info):
    return {key: (info or {}).get(key) for key in SETTINGS}


def same_settings(a, b):
    return bool(a) and bool(b) and settings_of(a) == settings_of(b)


def password_state(value):
    if value is None:
        return 'absent'
    if value == '':
        return 'empty'
    return 'placeholder' if value == MASK else 'other text'


def password_hidden(value):
    return password_state(value) in ('placeholder', 'empty')


def hashing(info):
    return num(info, 'hashRate') > 0


def mining(info):
    return hashing(info) and num(info, 'sharesAccepted') > 0


def asleep(info):
    return bool(info) and num(info, 'power') < 8 and num(info, 'hashRate') < 1


def after(seconds):
    return 'not within the limit' if seconds is None else 'after %d s' % seconds


def _object(raw):
    try:
        data = json.loads(raw.decode('utf-8'))
    except (ValueError, UnicodeDecodeError):
        return {}
    return data if isinstance(data, dict) else {}


class WebReply:
    def __init__(self, status, headers, raw, error=None):
        self.status, self.headers, self.raw, self.error = status, headers, raw, error
        self.data = raw
        if headers.get('content-encoding') == 'gzip':
            try:
                self.data = gzip.decompress(raw)
            except (OSError, EOFError):
                pass

    def text(self):
        return self.data.decode('utf-8', 'replace')

    def json(self):
        return _object(self.data)

    def brief(self):
        return 'no reply (%s)' % self.error if self.status is None else 'HTTP %d' % self.status


class Web:
    def __init__(self, address, port=80):
        self.address, self.port = address, port

    def call(self, method, path, body=None, headers=None, timeout=15, raw=None):
        """One request on its own connection. body is sent as JSON, raw as it is."""
        sent = {'Connection': 'close'}
        data = raw
        if raw is not None:
            sent['Content-Type'] = 'application/octet-stream'
        elif body is not None:
            data = json.dumps(body).encode('utf-8')
            sent['Content-Type'] = 'application/json'
        if data is not None:
            sent['Content-Length'] = str(len(data))
        sent.update(headers or {})
        link = http.client.HTTPConnection(self.address, self.port, timeout=timeout)
        try:
            link.request(method, path, body=data, headers=sent)
            reply = link.getresponse()
            return WebReply(reply.status, {k.lower(): v for k, v in reply.getheaders()}, reply.read())
        except (OSError, http.client.HTTPException) as error:
            return WebReply(None, {}, b'', error=type(error).__name__)
        finally:
            link.close()

    def declare(self, path, length, start=b'', timeout=20):
        """A POST request that declares a body length and sends only the start of the body."""
        head = ('POST %s HTTP/1.1\r\nHost: %s\r\nContent-Type: application/octet-stream\r\nContent-Length: %d\r\n'
                'Connection: close\r\n\r\n' % (path, self.address, length))
        got = b''
        try:
            with socket.create_connection((self.address, self.port), timeout=timeout) as sock:
                sock.sendall(head.encode('ascii') + start)
                while True:
                    chunk = sock.recv(4096)
                    if not chunk:
                        break
                    got += chunk
        except OSError:
            pass
        first, _, body = got.partition(b'\r\n\r\n')
        try:
            status = int(first.split()[1])
        except (IndexError, ValueError):
            status = None
        return WebReply(status, {}, body, error='closed')

    def info(self, timeout=10):
        reply = self.call('GET', '/api/system/info', timeout=timeout)
        return (reply.json() or None) if reply.status == 200 else None

    def patch(self, values):
        return self.call('PATCH', '/api/system', body=values)

    def tuned_frequencies(self):
        points = self.call('GET', '/api/system/voltage-tuning').json().get('points')
        return sorted(p.get('frequency_mhz') or 0 for p in points or [] if isinstance(p, dict))


class ServiceReply:
    def __init__(self, raw):
        self.raw, self.status, self.headers = raw, None, {}
        body = raw
        if raw.startswith(b'HTTP/'):
            head, _, body = raw.partition(b'\r\n\r\n')
            lines = head.decode('latin-1').split('\r\n')
            try:
                self.status = int(lines[0].split()[1])
            except (IndexError, ValueError):
                pass
            for line in lines[1:]:
                key, _, value = line.partition(':')
                self.headers[key.strip().lower()] = value.strip()
        self.json = _object(body)

    @property
    def code(self):
        return self.json.get('code')

    def refused(self):
        return self.code not in (0, None)

    def brief(self):
        if self.status is None:
            return 'closed without a reply' if not self.raw else 'reply without HTTP'
        text = 'HTTP %d' % self.status
        if 'code' in self.json:
            text += ', code %s (%s)' % (self.json.get('code'), self.json.get('msg'))
        return text


class Service:
    def __init__(self, address, port=10800):
        self.address, self.port = address, port
        self.duid = ''
        self.tick = int(time.time()) % 1000000

    def connect(self, timeout=4.0):
        return socket.create_connection((self.address, self.port), timeout=timeout)

    def exchange(self, payload, wait=8.0):
        got = b''
        try:
            with self.connect() as sock:
                sock.settimeout(wait)
                sock.sendall(payload)
                while True:
                    chunk = sock.recv(65536)
                    if not chunk:
                        break
                    got += chunk
        except OSError:
            pass
        return ServiceReply(got)

    def http(self, method, path, headers=(), body=None, host=''):
        """host: '' sends the address of the device, None sends no Host line."""
        lines = ['%s %s HTTP/1.1' % (method, path)]
        if host is not None:
            lines.append('Host: %s' % (host or '%s:%d' % (self.address, self.port)))
        lines += ['%s: %s' % pair for pair in headers]
        data = b''
        if body is not None:
            data = json.dumps(body).encode('utf-8')
            lines += ['Content-Type: application/json', 'Content-Length: %d' % len(data)]
        lines.append('Connection: close')
        return self.exchange(('\r\n'.join(lines) + '\r\n\r\n').encode('ascii') + data)

    def get(self, path):
        return self.http('GET', path)

    def post(self, path, param=None, headers=()):
        """A command: the device identifier, the command, a counter and the parameters."""
        if not self.duid:
            self.duid = self.get('/local/product/duid').json.get('duid') or ''
        self.tick += 1
        body = {'duid': self.duid, 'cmd': path, 'tick': self.tick}
        if param is not None:
            body['param'] = param
        return self.http('POST', path, headers=headers, body=body)

    def config(self, *names):
        param = self.post('/api/v1/config_get', list(names)).json.get('param')
        return param if isinstance(param, dict) else {}

    def pools(self):
        return [p for p in self.post('/api/v1/pools_get').json.get('pools') or [] if isinstance(p, dict)]

    def schedule(self):
        return self.post('/api/v1/scheduled_get').json.get('scheduleds')

    def zone(self):
        return self.get('/api/v1/time_get').json.get('TimeArea') or 'UTC'

    def seconds_until_closed(self, start, every=None, limit=16.0):
        """Opens a connection, sends the start of a request, and measures when the device closes it."""
        began = time.monotonic()
        next_byte = began + every if every else None
        with self.connect() as sock:
            if start:
                sock.sendall(start)
            sock.settimeout(0.25)
            while time.monotonic() - began < limit:
                try:
                    if not sock.recv(4096):
                        return time.monotonic() - began
                except socket.timeout:
                    pass
                except OSError:
                    return time.monotonic() - began
                if next_byte and time.monotonic() >= next_byte:
                    next_byte += every
                    try:
                        sock.sendall(b'x')
                    except OSError:
                        return time.monotonic() - began
        return None

    def wait_ready(self, seconds=60):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            try:
                self.connect(timeout=2.0).close()
                return True
            except OSError:
                time.sleep(1.0)
        return False


class Skip(Exception):
    """Raised by a group whose starting condition does not hold on this device."""


class Kit:
    def __init__(self, web, service, files=None, emulator=False):
        self.web, self.service, self.files, self.emulator = web, service, files or {}, emulator
        self.results = []
        self.group = ''
        self._read_at = {}

    # ---- the table ---------------------------------------------------------------------------
    def check(self, title, got, ok):
        """One line of the table. ok is True, False, or None for a check that does not apply here."""
        number = 1 + sum(1 for r in self.results if r[0] == self.group)
        self.results.append((self.group, number, title, hide(str(got)), ok))
        print(self.line(self.results[-1]), flush=True)

    def board_check(self, title, got, ok):
        """A check of something that only the board has: a measured value, the Wi-Fi, the hash rate."""
        if self.emulator:
            got, ok = 'not in the emulator', None
        self.check(title, got, ok)

    @staticmethod
    def line(row):
        group, number, title, got, ok = row
        return '%s  %-16s %2d  %s: %s' % ({True: 'PASS', False: 'FAIL', None: 'skip'}[ok], group, number, title, got)

    def check_settings(self, start, title='all settings as before the group'):
        ok = same_settings(self.web.info(), start)
        self.check(title, 'same' if ok else 'DIFFERENT', ok)

    @staticmethod
    def note(text):
        print('      .. ' + hide(text), flush=True)

    # ---- mining or asleep --------------------------------------------------------------------
    def asleep(self, info):
        """A board that is asleep uses less than 8 W. The emulator measures no power, so there the firmware is asked."""
        if self.emulator:
            return self.service.get('/api/v1/heart').json.get('work_mode') == 'sleep'
        return asleep(info)

    def awake(self, info):
        """True when the chip hashes. The emulator has no chip, so there it is enough that the firmware is not asleep."""
        return not self.asleep(info) if self.emulator else hashing(info)

    def follow_chip(self, done, seconds):
        """The same as follow(), for something that takes a chip. The emulator does not wait for it."""
        return ({}, None) if self.emulator else self.follow(done, seconds)

    # ---- waiting -----------------------------------------------------------------------------
    def follow(self, done, seconds, pause=5):
        """Reads the status until done(info) holds. Returns (last info, seconds needed or None)."""
        if self.emulator:
            pause = 1   # nothing has to warm up or cool down there
        began, last, info = time.monotonic(), None, None
        while time.monotonic() - began < seconds:
            now = self.web.info(timeout=5)
            if now is not None:
                info = now
                state = (hashing(info), num(info, 'sharesAccepted') > 0, info.get('vtStage'))
                if state != last:
                    last = state
                    self.note('%d s: %.0f GH/s, %d shares, %.1f W, core %d mV' % (
                        time.monotonic() - began, num(info, 'hashRate'), num(info, 'sharesAccepted'), num(info, 'power'),
                        num(info, 'coreVoltageActual')))
                if done(info):
                    return info, time.monotonic() - began
            time.sleep(pause)
        return info or {}, None

    def seconds_since_start(self):
        """The counter of the local service that starts at zero when the chip starts."""
        value = self.service.get('/api/v1/time_get').json.get('UtcTime')
        if not isinstance(value, (int, float)):
            return None
        self._read_at[float(value)] = time.monotonic()
        return float(value)

    def no_restart_since(self, mark):
        """Returns (text, True when the chip did not restart since the mark was read)."""
        now = self.seconds_since_start()
        if mark is None or now is None:
            return 'the counter of the device could not be read', False
        return '%d -> %d s since the start' % (mark, now), time.monotonic() - now <= self._read_at[mark] - mark + 4

    def wait_restart(self, mark, seconds=240):
        """Waits until the chip has restarted and answers. mark: seconds_since_start() before the command.

        The clock time of the last start is compared, not the counter alone: the mark can be small when it
        was read shortly after an earlier restart.
        """
        began, down = time.monotonic(), False
        started_at = self._read_at[mark] - mark if mark in self._read_at else None
        while time.monotonic() - began < seconds:
            info = self.web.info(timeout=4)
            if info is None:
                down = True
            else:
                now = self.seconds_since_start()
                if started_at is None:
                    restarted = down
                else:
                    restarted = now is not None and time.monotonic() - now > started_at + 4
                if restarted:
                    self.service.wait_ready()
                    return info, time.monotonic() - began
            time.sleep(2)
        return None, time.monotonic() - began

    def restart(self, title):
        mark = self.seconds_since_start()
        self.web.call('POST', '/api/system/restart')
        info, seconds = self.wait_restart(mark)
        self.check(title, 'answers again after %d s' % seconds, bool(info))
        return info
