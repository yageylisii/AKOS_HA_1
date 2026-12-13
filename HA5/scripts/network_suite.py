#!/usr/bin/env python3
"""локальный запуск и сетевые проверки канатной дороги"""
import argparse
import json
from pathlib import Path
import re
import signal
import socket
import struct
import subprocess
import sys
import time
import threading

ROOT = Path(__file__).resolve().parents[1]
MAGIC, VERSION = 0x41433436, 3


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


class Run:
    def __init__(self, name, config='settings_small.txt', delay=0, port=0, seed=12345, role_only=False):
        self.path = ROOT / 'logs' / name
        self.path.mkdir(parents=True, exist_ok=True)
        self.processes = []
        self.files = []
        self.sockets = []
        self.config = ROOT / 'scripts' / config
        values = [line.split('#')[0].strip() for line in self.config.read_text().splitlines()]
        self.cabins = int(next(v for v in values if v))
        if not port:
            with socket.socket(type=socket.SOCK_DGRAM) as probe:
                probe.bind(('127.0.0.1', 0))
                port = probe.getsockname()[1]
        self.port = port
        self.delay, self.seed = delay, seed
        self.role_only = role_only

    def __enter__(self):
        self.server = self.start('server', 'cc_server', [str(self.port), '--host', '127.0.0.1',
            '--config', str(self.config), '--delay', str(self.delay), '--seed', str(self.seed),
            '--log', str(self.path / 'events.txt'), *(['--role-only'] if self.role_only else [])])
        self.until('server', 'сервер канатной дороги слушает')
        return self

    def __exit__(self, *_):
        # сначала останавливаем сервер, чтобы клиенты успели получить итоги
        if self.server.poll() is None:
            self.server.terminate()
        for _, process in self.processes:
            if process.poll() is None:
                try:
                    process.wait(timeout=4)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
        for sock in self.sockets:
            sock.close()
        for handle in self.files:
            handle.close()

    def text(self, label='server'):
        return (self.path / (label + '.txt')).read_text(errors='replace')

    def start(self, label, executable, args):
        handle = open(self.path / (label + '.txt'), 'w')
        self.files.append(handle)
        process = subprocess.Popen([str(ROOT / executable), *args], cwd=ROOT,
            stdin=subprocess.DEVNULL, stdout=handle, stderr=subprocess.STDOUT)
        self.processes.append((label, process))
        return process

    def client(self, label, executable, *args):
        return self.start(label, executable, ['127.0.0.1', str(self.port), *args, '--wait', '2'])

    def until(self, label, fragment, timeout=15):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if fragment in self.text(label):
                return
            if self.server.poll() is not None:
                raise RuntimeError(f'{label}: server exited before {fragment!r}; {self.text()[-1000:]}')
            time.sleep(.02)
        raise RuntimeError(f'{label}: timeout waiting for {fragment!r}; {self.path}')

    def participants(self, skip=None):
        result = {}
        roles = [('operator', 'cc_operator', []), ('station-A', 'cc_station', ['A']),
                 ('station-B', 'cc_station', ['B'])]
        roles += [(f'cabin-{i}', 'cc_cabin', [str(i)]) for i in range(1, self.cabins + 1)]
        for label, executable, args in roles:
            if label != skip:
                result[label] = self.client(label, executable, *args)
        return result

    def finish(self, failed=(), evacuated=False, timeout=50):
        self.server.wait(timeout=timeout)
        require(self.server.returncode == 0, f'server failed; {self.path}')
        for label, process in self.processes:
            process.wait(timeout=5)
            require(label in failed or process.returncode == 0,
                    f'{label}: exit {process.returncode}; {self.path}')
        text = self.text()
        require('нарушений не обнаружено' in text, f'invariant failure; {self.path}')
        numbers = {}
        for key, title in [('accepted', 'Принято пассажиров'), ('delivered', 'Доставлено пассажиров'),
                           ('evacuated', 'Эвакуировано пассажиров')]:
            match = re.search(title + r':\s+(\d+)', text)
            require(match is not None, f'missing {title}; {self.path}')
            numbers[key] = int(match[1])
        require(numbers['accepted'] == numbers['delivered'] + numbers['evacuated'],
                f'passengers lost; {self.path}')
        if not evacuated:
            require(numbers['evacuated'] == 0, f'unexpected evacuation; {self.path}')
        return numbers

    def raw(self):
        sock = socket.socket(type=socket.SOCK_DGRAM)
        sock.connect(('127.0.0.1', self.port))
        self.sockets.append(sock)
        return sock


def basic(config, name):
    with Run(name, config) as run:
        run.client('observer-1', 'cc_observer')
        run.client('observer-2', 'cc_observer', '--no-board')
        run.until('observer-1', 'подключено')
        run.until('observer-2', 'подключено')
        run.participants()
        result = run.finish()
        for observer in ['observer-1', 'observer-2']:
            require('Итоги работы' in run.text(observer), f'{observer} missed shutdown')
        return result


def reconnect(demo=False):
    with Run('demo-reconnect' if demo else 'test-reconnect', delay=40) as run:
        observer = run.client('observer-old', 'cc_observer')
        run.client('observer-stable', 'cc_observer')
        roles = run.participants()
        run.until('server', 'начал посадку')
        observer.send_signal(signal.SIGINT)
        roles['cabin-1'].send_signal(signal.SIGINT)
        observer.wait(timeout=4)
        roles['cabin-1'].wait(timeout=4)
        run.until('server', 'моделирование приостановлено')
        # даём серверу поработать без кабины и возвращаем её на то же место
        time.sleep(.2)
        require(run.server.poll() is None, 'server died after cabin disconnected')
        run.client('cabin-restarted', 'cc_cabin', '1')
        run.client('observer-restarted', 'cc_observer')
        run.until('server', 'моделирование продолжается')
        result = run.finish()
        require('Итоги работы' in run.text('observer-restarted'), 'new observer missed final state')
        if demo:
            print(run.text())
        return result


def stop_server(console=False):
    with Run('test-console' if console else 'test-signal', delay=40) as run:
        # для проверки команды q передаём серверу канал вместо пустого ввода
        if console:
            run.server.terminate()
            run.server.wait(timeout=4)
            handle = open(run.path / 'server.txt', 'w')
            run.files.append(handle)
            run.server = subprocess.Popen([str(ROOT / 'cc_server'), str(run.port), '--host', '127.0.0.1',
                '--config', str(run.config), '--delay', '40', '--seed', '12345',
                '--log', str(run.path / 'events.txt')], cwd=ROOT, stdin=subprocess.PIPE,
                stdout=handle, stderr=subprocess.STDOUT)
            run.processes = [('server', run.server)]
            run.until('server', 'сервер канатной дороги слушает')
        run.client('observer', 'cc_observer')
        run.until('observer', 'подключено')
        run.participants()
        run.until('server', 'начал посадку')
        if console:
            run.server.stdin.write(b'q\n')
            run.server.stdin.flush()
        else:
            run.server.send_signal(signal.SIGINT)
        result = run.finish(evacuated=True)
        require(result['evacuated'] > 0, 'evacuation was not exercised')
        require('клиент закрывается' in run.text('observer') or
                'клиент закрывается' in run.text('cabin-1'), 'no SHUTDOWN message')
        return result


def killed_participant():
    with Run('test-killed', delay=40) as run:
        roles = run.participants()
        run.until('server', 'начал посадку')
        roles['operator'].kill()
        roles['operator'].wait(timeout=4)
        run.until('server', 'моделирование приостановлено')
        run.client('operator-restarted', 'cc_operator')
        return run.finish(failed=('operator',))


def duplicate_and_partial():
    with Run('test-protocol') as run:
        partial = run.raw()
        partial.sendall(struct.pack('!I', MAGIC))
        run.client('operator', 'cc_operator')
        run.until('operator', 'подключено')
        duplicate = run.client('duplicate', 'cc_operator')
        duplicate.wait(timeout=4)
        require(duplicate.returncode != 0 and 'занят' in run.text('duplicate'),
                'duplicate participant was not rejected')
        alien = run.raw()
        alien.sendall(struct.pack('!III', 0xDEADBEEF, 1, 0))
        run.client('observer', 'cc_observer')
        run.participants(skip='operator')
        result = run.finish(failed=('duplicate',))
        partial.close()
        return result


def stalled_participant():
    with Run('test-timeout', delay=40) as run:
        roles = run.participants()
        run.until('server', 'начал посадку')
        roles['cabin-1'].send_signal(signal.SIGSTOP)
        try:
            run.until('server', 'не ответил на такт вовремя', timeout=14)
            run.client('cabin-restarted', 'cc_cabin', '1')
            roles['cabin-1'].kill()
            roles['cabin-1'].wait(timeout=4)
            return run.finish(failed=('cabin-1',))
        finally:
            if roles['cabin-1'].poll() is None:
                roles['cabin-1'].kill()


def slow_observer():
    with Run('test-backpressure', 'settings_backpressure.txt') as run:
        slow = socket.socket(type=socket.SOCK_DGRAM)
        slow.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
        slow.settimeout(3)
        slow.connect(('127.0.0.1', run.port))
        run.sockets.append(slow)
        # этот наблюдатель ничего не читает и не подтверждает завершение
        hello = struct.pack('!IIII', VERSION, 14772, 3, 0xFFFFFFFF)
        slow.send(struct.pack('!6I', MAGIC, 42, 1, 0, len(hello), 0) + hello)
        run.until('server', 'подключение — наблюдатель 1')
        run.client('observer-healthy', 'cc_observer', '--no-board')
        run.participants()
        result = run.finish(timeout=20)
        require('Итоги работы' in run.text('observer-healthy'), 'healthy observer missed shutdown')
        return result


def check_sender():
    # ответ с другого порта не должен завершить регистрацию даже при совпадении сеанса
    with socket.socket(type=socket.SOCK_DGRAM) as server, socket.socket(type=socket.SOCK_DGRAM) as other:
        server.bind(('127.0.0.1', 0))
        server.settimeout(2)
        command = [str(ROOT / 'cc_operator'), '127.0.0.1', str(server.getsockname()[1]), '--wait', '2']
        with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as client:
            hello, peer = server.recvfrom(2048)
            magic, session, kind, _, _, _ = struct.unpack_from('!6I', hello)
            require(magic == MAGIC and kind == 1, 'expected HELLO')
            # отправляем отказ с постороннего порта и ждём повтор исходного запроса
            reject = struct.pack('!6I', MAGIC, session, 3, 0, 4, 0)
            other.sendto(reject + b'fake', peer)
            retry, sender = server.recvfrom(2048)
            require(retry == hello and sender == peer, 'registration changed after timeout')
            server.sendto(reject + b'real', peer)
            output, _ = client.communicate(timeout=3)
            require(client.returncode != 0 and b'real' in output and b'fake' not in output,
                    'client accepted a reply from another port')
    return {'wrong_port_ignored': True}


def packet_loss():
    # посредник между оператором и сервером теряет часть запроса и часть ответа
    with Run('test-loss') as run, socket.socket(type=socket.SOCK_DGRAM) as relay:
        relay.bind(('127.0.0.1', 0))
        relay.settimeout(.1)
        server = ('127.0.0.1', run.port)
        dropped = set()
        stopped = threading.Event()

        def forward():
            operator = None
            while not stopped.is_set():
                try:
                    data, source = relay.recvfrom(2048)
                except socket.timeout:
                    continue
                if source != server:
                    operator = source
                target = operator if source == server else server
                _, _, kind, _, _, offset = struct.unpack_from('!6I', data)
                if kind in (2, 4, 5) and not offset and kind not in dropped:
                    dropped.add(kind)
                    continue
                relay.sendto(data, target)
                if kind == 5 and offset == 1200:
                    relay.sendto(data, target)

        thread = threading.Thread(target=forward)
        thread.start()
        try:
            run.start('operator', 'cc_operator', ['127.0.0.1', str(relay.getsockname()[1])])
            run.participants(skip='operator')
            result = run.finish()
            require(dropped == {2, 4, 5}, 'packet loss was not exercised')
            require(result['delivered'] == 6, 'wrong result after retries')
            return result
        finally:
            stopped.set()
            thread.join()


def separate_views():
    with Run('test-separate-views', role_only=True) as run:
        run.participants()
        run.server.wait(timeout=30)
        for label, process in run.processes:
            process.wait(timeout=4)
            require(process.returncode == 0, f'{label} failed in separate views mode')
        require('Пассажир' not in run.text() and 'Итоги работы' not in run.text(),
                'server printed integrated information in base mode')
        require('Пассажир' in run.text('station-A') and 'Кабина' in run.text('cabin-1'),
                'role-specific events are missing')
        return {'role_views_only': True}


def cli_errors():
    commands = [('cc_server', ['0']), ('cc_server', ['65536']),
                ('cc_station', ['127.0.0.1', '1234', 'C']),
                ('cc_cabin', ['127.0.0.1', '1234', '999'])]
    for executable, args in commands:
        result = subprocess.run([str(ROOT / executable), *args], capture_output=True, timeout=4)
        require(result.returncode != 0, f'{executable} accepted bad arguments: {args}')
    return {'rejected_commands': len(commands)}


def tests():
    cases = [('small', lambda: basic('settings_small.txt', 'test-small')),
             ('weather-and-breakdowns', lambda: basic('settings.txt', 'test-weather')),
             ('stress', lambda: basic('settings_stress.txt', 'test-stress')),
             ('sender-check', check_sender), ('packet-loss', packet_loss), ('reconnect', reconnect), ('signal-shutdown', stop_server),
             ('console-shutdown', lambda: stop_server(console=True)),
             ('killed-participant', killed_participant), ('duplicate-and-partial', duplicate_and_partial),
             ('reply-timeout', stalled_participant), ('slow-observer', slow_observer),
             ('separate-views', separate_views), ('invalid-arguments', cli_errors)]
    results = {}
    for name, action in cases:
        results[name] = action()
        print(f'PASS {name}: {results[name]}', flush=True)
    (ROOT / 'logs' / 'test-results.json').write_text(json.dumps(results, indent=2) + '\n')
    print(f'Network tests passed: {len(results)} scenarios')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=['local', 'reconnect', 'test'])
    parser.add_argument('--config', default='settings.txt')
    parser.add_argument('--port', type=int, default=0)
    parser.add_argument('--delay', type=int, default=100)
    args = parser.parse_args()
    if args.mode == 'test':
        tests()
    elif args.mode == 'reconnect':
        reconnect(demo=True)
    else:
        with Run('local', args.config, args.delay, args.port) as run:
            run.client('observer', 'cc_observer')
            run.participants()
            print(f'Локальный UDP-сервер: 127.0.0.1:{run.port}; журналы: {run.path}', flush=True)
            position = 0
            while run.server.poll() is None:
                text = run.text('observer')
                print(text[position:], end='', flush=True)
                position = len(text)
                time.sleep(.05)
            run.finish(timeout=600)
            print(run.text('observer')[position:], end='')


if __name__ == '__main__':
    try:
        main()
    except (RuntimeError, OSError, subprocess.TimeoutExpired, KeyboardInterrupt) as error:
        print(f'ERROR: {error}', file=sys.stderr)
        sys.exit(1)
