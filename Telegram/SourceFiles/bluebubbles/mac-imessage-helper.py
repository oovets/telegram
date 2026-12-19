#!/usr/bin/env python3
# This file is part of Telegram Desktop.
# For license and copyright information, see https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL.

import contextlib
import fcntl
import filecmp
import hashlib
import json
import os
import plistlib
import re
import select
import sqlite3
import stat
import subprocess
import sys
import tempfile
import time
import uuid
from pathlib import Path


VERSION = 1
CLI_ARGUMENTS = 2
CLI_TEXT_WHITESPACE = (
    ' \t\n\v\f\r\x85\xa0\u1680\u2000\u2001\u2002\u2003\u2004\u2005\u2006'
    '\u2007\u2008\u2009\u200a\u200b\u2028\u2029\u202f\u205f\u3000'
)
MAX_INPUT = 64 * 1024
MAX_RECORDS = 128
INPUT_TIMEOUT = 5
JOB_TIMEOUT = 75
CONTROL_TIMEOUT = 4
CLI_NAME = 'tdesktop-imessage-cli'
LAUNCHCTL = '/bin/launchctl'
NONCE = re.compile(r'[A-Za-z0-9_-]{1,128}')
MESSAGE_GUID = re.compile(r'[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}', re.I)
CHAT_GUID = re.compile(r'(iMessage|any);([-+]);[^;\x00-\x1f\x7f]{1,512}')
FINGERPRINT = re.compile(r'[0-9a-f]{64}')
TAPBACK_CODES = {
    'heart': 2000,
    'like': 2001,
    'dislike': 2002,
    'laugh': 2003,
    'emphasize': 2004,
    'question': 2005,
}
WORKER_REJECTED = {'worker_preflight_failed', 'cli_spawn_failed'}
WORKER_UNCONFIRMED = {'cli_failed', 'cli_timeout', 'receipt_pending'}
JOURNAL_REASONS = WORKER_REJECTED | WORKER_UNCONFIRMED | {
    'launch_failed', 'worker_timeout', 'receipt_unavailable', 'legacy_arguments',
}


class Rejected(Exception):
    pass


def nonce(value):
    return value if isinstance(value, str) and NONCE.fullmatch(value) else ''


def distinct_fields(pairs):
    result = dict(pairs)
    if len(result) != len(pairs):
        raise Rejected('invalid_request')
    return result


def read_input():
    data = bytearray()
    deadline = time.monotonic() + INPUT_TIMEOUT
    while len(data) <= MAX_INPUT:
        left = deadline - time.monotonic()
        if left <= 0 or not select.select([0], [], [], left)[0]:
            break
        chunk = os.read(0, MAX_INPUT + 1 - len(data))
        if not chunk:
            return json.loads(data.decode('utf-8'), object_pairs_hook=distinct_fields)
        data.extend(chunk)
    raise Rejected('invalid_request')


def validate(value):
    if not isinstance(value, dict):
        raise Rejected('invalid_request')
    op = value.get('op')
    field = 'text' if op == 'reply' else 'reaction'
    if (
        type(value.get('version')) is not int or value['version'] != VERSION
        or op not in ('reply', 'react') or not nonce(value.get('id'))
        or set(value) != {'version', 'id', 'op', 'chat', 'message', field}
        or not isinstance(value['chat'], str) or not CHAT_GUID.fullmatch(value['chat'])
        or not isinstance(value['message'], str) or not MESSAGE_GUID.fullmatch(value['message'])
        or not isinstance(value[field], str)
    ):
        raise Rejected('invalid_request')
    if op == 'reply':
        if not reply_text(value['text']) or '\0' in value['text']:
            raise Rejected('invalid_request')
        value['text'].encode('utf-8')
    elif value['reaction'] not in TAPBACK_CODES:
        raise Rejected('invalid_request')


def response(request_id, status, reason=None, message_guid=None):
    result = {'version': VERSION, 'id': request_id, 'status': status}
    if reason:
        result['reason'] = reason
    if status == 'confirmed' and message_guid:
        result['messageGuid'] = message_guid
    return result


def reply_text(text):
    return text.strip(CLI_TEXT_WHITESPACE)


def state_directory():
    path = Path.home() / '.local/state/tdesktop-imessage-helper'
    path.mkdir(mode=0o700, parents=True, exist_ok=True)
    info = path.lstat()
    if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077:
        raise Rejected('state_unavailable')
    return path


@contextlib.contextmanager
def lock(path):
    fd = os.open(path, os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600)
    try:
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077:
            raise Rejected('state_unavailable')
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise Rejected('helper_busy') from None
        yield
    finally:
        os.close(fd)


def trusted_cli(path):
    try:
        info = path.stat()
    except OSError:
        return False
    return (
        stat.S_ISREG(info.st_mode) and info.st_uid in (0, os.getuid())
        and not info.st_mode & 0o022 and os.access(path, os.X_OK)
    )


def find_cli():
    sibling = Path(__file__).absolute().parent / CLI_NAME
    temporary = Path(tempfile.gettempdir()) / CLI_NAME
    if sibling.exists():
        if trusted_cli(sibling):
            if trusted_cli(temporary):
                with contextlib.suppress(OSError):
                    if filecmp.cmp(sibling, temporary, shallow=False):
                        return temporary
            return sibling
    elif trusted_cli(temporary):
        return temporary
    raise Rejected('cli_unavailable')


@contextlib.contextmanager
def messages_database():
    path = Path.home() / 'Library/Messages/chat.db'
    database = sqlite3.connect(path.as_uri() + '?mode=ro', uri=True, timeout=1.0)
    try:
        database.row_factory = sqlite3.Row
        database.execute('PRAGMA query_only=ON')
        yield database
    finally:
        database.close()


def lookup_target(database, request):
    _, suffix = request['chat'].split(';', 1)
    rows = database.execute('''
        SELECT DISTINCT c.ROWID AS chat_rowid, c.guid AS chat_guid, m.guid AS message_guid
        FROM message m
        JOIN chat_message_join j ON j.message_id = m.ROWID
        JOIN chat c ON c.ROWID = j.chat_id
        WHERE m.guid COLLATE NOCASE = ? AND m.service = 'iMessage'
            AND c.guid IN (?, ?)
    ''', (request['message'], 'iMessage;' + suffix, 'any;' + suffix)).fetchall()
    exact = [row for row in rows if row['chat_guid'] == request['chat']]
    matches = exact or rows
    if len(matches) != 1:
        raise Rejected('target_not_imessage')
    return dict(matches[0])


def associations(guid):
    return guid, 'p:0/' + guid, 'bp:' + guid


def candidate_rows(database, request, target, baseline):
    association = 'associated_message_guid' if request['op'] == 'react' else 'thread_originator_guid'
    return database.execute(f'''
        SELECT DISTINCT m.ROWID AS row_id, m.guid, m.text, m.associated_message_type,
            m.is_from_me, m.is_sent, m.is_delivered, m.error
        FROM message m
        JOIN chat_message_join j ON j.message_id = m.ROWID
        WHERE j.chat_id = ? AND m.ROWID > ? AND m.service = 'iMessage'
            AND m.{association} COLLATE NOCASE IN (?, ?, ?)
        ORDER BY m.ROWID
    ''', (target['chat_rowid'], baseline, *associations(target['message_guid'])))


def message_sent(row):
    return not row['error'] and (row['is_sent'] or row['is_delivered'])


def existing_reaction(database, request, target, records):
    own = {record.get('optimistic') for record in records if record['status'] == 'confirmed'}
    active = None
    for row in candidate_rows(database, request, target, 0):
        guid = row['guid']
        if row['error'] or not (row['is_from_me'] or guid and guid.upper() in own):
            continue
        code = row['associated_message_type']
        if code in range(2000, 2008):
            active = row
        elif active is not None and code == active['associated_message_type'] + 1000:
            active = None
    if active is not None and active['associated_message_type'] == TAPBACK_CODES[request['reaction']]:
        if not message_sent(active):
            return 'unconfirmed', 'receipt_pending', None
        guid = active['guid']
        return 'confirmed', None, guid.upper() if guid and MESSAGE_GUID.fullmatch(guid) else None
    return None


def observe(database, request, target, record):
    expected_text = reply_text(request['text']) if request['op'] == 'reply' else None
    for row in candidate_rows(database, request, target, record['baseline']):
        if row['error']:
            continue
        guid = row['guid']
        if not guid or not MESSAGE_GUID.fullmatch(guid):
            continue
        guid = guid.upper()
        if request['op'] == 'reply':
            if row['is_from_me'] and message_sent(row) and row['text'] == expected_text:
                record['message_guid'] = guid
                return True
        elif row['associated_message_type'] == TAPBACK_CODES[request['reaction']]:
            if row['is_from_me']:
                record['optimistic'] = guid
                if message_sent(row):
                    record['message_guid'] = guid
                    return True
            elif row['is_delivered'] and guid == record.get('optimistic'):
                record['message_guid'] = guid
                return True
    return False


def fingerprint(request, target, *, legacy=False):
    if request['op'] == 'reply':
        argument = request['text'] if legacy else reply_text(request['text'])
    else:
        argument = request['reaction']
    identity = [target['chat_rowid'], target['message_guid'].upper(), request['op'], argument]
    return hashlib.sha256(json.dumps(identity, ensure_ascii=False).encode('utf-8')).hexdigest()


def read_journal(path):
    try:
        with os.fdopen(os.open(path, os.O_RDONLY | os.O_NOFOLLOW), 'rb') as file:
            info = os.fstat(file.fileno())
            if not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077:
                raise Rejected('state_unavailable')
            records = json.loads(file.read(128 * 1024))
    except FileNotFoundError:
        return []
    except ValueError:
        raise Rejected('state_unavailable') from None
    if not isinstance(records, list) or len(records) > MAX_RECORDS:
        raise Rejected('state_unavailable')
    for record in records:
        if (
            not isinstance(record, dict) or not nonce(record.get('id'))
            or not isinstance(record.get('hash'), str) or not FINGERPRINT.fullmatch(record['hash'])
            or record.get('status') not in ('confirmed', 'rejected', 'unconfirmed')
            or type(record.get('baseline')) is not int or record['baseline'] < 0
            or ('cli_arguments' in record and record['cli_arguments'] != CLI_ARGUMENTS)
            or ('reason' in record and not (
                isinstance(record['reason'], str) and record['reason'] in JOURNAL_REASONS
            ))
            or ('optimistic' in record and not (
                isinstance(record['optimistic'], str) and MESSAGE_GUID.fullmatch(record['optimistic'])
            ))
            or ('message_guid' in record and not (
                isinstance(record['message_guid'], str)
                and MESSAGE_GUID.fullmatch(record['message_guid'])
            ))
        ):
            raise Rejected('state_unavailable')
    return records


def write_journal(path, records):
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as file:
        temporary = Path(file.name)
        try:
            file.write(json.dumps(records, separators=(',', ':')).encode('utf-8'))
            file.flush()
            os.fsync(file.fileno())
            os.replace(temporary, path)
        finally:
            temporary.unlink(missing_ok=True)


def append_record(records, record):
    if len(records) == MAX_RECORDS:
        old = next((i for i, item in enumerate(records) if item['status'] != 'unconfirmed'), None)
        if old is None:
            raise Rejected('state_unavailable')
        records.pop(old)
    records.append(record)


def launchctl(*arguments):
    return subprocess.run(
        [LAUNCHCTL, *arguments],
        stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        timeout=CONTROL_TIMEOUT, check=False,
    ).returncode == 0


def gui_domain():
    domain = f'gui/{os.getuid()}'
    if not launchctl('print', domain):
        raise Rejected('gui_unavailable')
    return domain


def probe():
    find_cli()
    gui_domain()
    with messages_database() as database:
        database.execute('SELECT guid, service FROM message LIMIT 1').fetchone()
    return response('', 'confirmed', 'readiness_only')


def agent_worker(directory):
    info = directory.lstat()
    if (
        not directory.is_absolute() or not directory.name.startswith('tdesktop-imessage-')
        or not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077
    ):
        return
    completed = directory / 'finished'
    reason = 'worker_preflight_failed'
    try:
        path = directory / 'request.json'
        value = json.loads(path.read_bytes())
        path.unlink()
        request = value['request']
        validate(request)
        cli = Path(value['cli'])
        if not trusted_cli(cli):
            return
        with lock(state_directory() / 'worker.lock'):
            left = value['deadline'] - time.monotonic()
            if left <= 0:
                return
            env = {key: val for key, val in os.environ.items() if not key.startswith('IMESSAGE_')}
            if request['op'] == 'reply':
                argument = reply_text(request['text'])
                if argument.startswith('-'):
                    argument = ' ' + argument
            else:
                argument = request['reaction']
            reason = 'cli_spawn_failed'
            with subprocess.Popen(
                [str(cli), '--no-events', '--use-secondary-instance', '--verbose', '--json',
                 request['op'], value['chat'], value['message'], argument],
                stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                env=env,
            ) as process:
                reason = 'cli_failed'
                try:
                    exit_code = process.wait(timeout=max(0, value['deadline'] - time.monotonic()))
                except subprocess.TimeoutExpired:
                    reason = 'cli_timeout'
                    process.kill()
                    process.wait()
                else:
                    if exit_code == 0:
                        reason = 'receipt_pending'
    except (OSError, ValueError, UnicodeError, KeyError, TypeError, Rejected, subprocess.SubprocessError):
        return
    finally:
        with contextlib.suppress(OSError):
            staged = completed.with_suffix('.tmp')
            staged.write_text(reason, encoding='ascii')
            staged.replace(completed)


def run_agent(database, request, target, record, journal, records, cli, domain):
    label = 'org.telegram.desktop.imessage.' + uuid.uuid4().hex
    deadline = time.monotonic() + JOB_TIMEOUT
    with tempfile.TemporaryDirectory(prefix='tdesktop-imessage-') as name:
        directory = Path(name)
        (directory / 'request.json').write_text(json.dumps({
            'request': request, 'chat': target['chat_guid'], 'message': target['message_guid'],
            'cli': str(cli), 'deadline': deadline,
        }), encoding='utf-8')
        plist = directory / 'job.plist'
        plist.write_bytes(plistlib.dumps({
            'Label': label,
            'ProgramArguments': [sys.executable, str(Path(__file__).absolute()), '--worker', name],
            'RunAtLoad': True,
            'StandardOutPath': os.devnull,
            'StandardErrorPath': os.devnull,
        }))
        try:
            try:
                started = launchctl('bootstrap', domain, str(plist))
            except (OSError, subprocess.SubprocessError):
                started = False
            if not started:
                return 'unconfirmed', 'launch_failed'
            completed = directory / 'finished'
            finished_at = None
            confirmed = False
            reason = 'worker_timeout'
            while time.monotonic() < deadline:
                if not confirmed:
                    optimistic = record.get('optimistic')
                    confirmed = observe(database, request, target, record)
                    if record.get('optimistic') != optimistic:
                        write_journal(journal, records)
                # The CLI closes its own Messages instance when it exits.
                if confirmed and completed.exists():
                    return 'confirmed', None
                if finished_at is None and completed.exists():
                    worker_reason = completed.read_text(encoding='ascii')
                    if worker_reason in WORKER_REJECTED:
                        return 'rejected', worker_reason
                    if worker_reason in WORKER_UNCONFIRMED:
                        reason = worker_reason
                    finished_at = time.monotonic()
                elif finished_at is not None and time.monotonic() - finished_at >= 3:
                    break
                time.sleep(0.25)
            return ('confirmed', None) if confirmed else ('unconfirmed', reason)
        finally:
            with contextlib.suppress(OSError, subprocess.SubprocessError):
                launchctl('bootout', domain + '/' + label)


def operation(request):
    validate(request)
    state = state_directory()
    journal = state / 'requests.json'
    with lock(state / 'request.lock'), messages_database() as database:
        target = lookup_target(database, request)
        identity = fingerprint(request, target)
        legacy_identity = fingerprint(request, target, legacy=True)
        records = read_journal(journal)
        for record in reversed(records):
            legacy = 'cli_arguments' not in record
            matches = record['hash'] == (legacy_identity if legacy else identity)
            same_id = record['id'] == request['id']
            same_pending = matches and record['status'] == 'unconfirmed'
            if not same_id and not same_pending:
                continue
            if not matches:
                raise Rejected('request_id_conflict')
            if record['status'] == 'unconfirmed':
                optimistic = record.get('optimistic')
                confirmed = observe(database, request, target, record)
                if confirmed:
                    record['status'] = 'confirmed'
                    record.pop('reason', None)
                    if not same_id:
                        append_record(records, {**record, 'id': request['id']})
                elif legacy and not record.get('optimistic'):
                    record.update(status='rejected', reason='legacy_arguments')
                    write_journal(journal, records)
                    if not same_id:
                        continue
                if confirmed or record.get('optimistic') != optimistic:
                    write_journal(journal, records)
            return record['status'], record.get('reason'), record.get('message_guid')
        if request['op'] == 'react':
            prior = existing_reaction(database, request, target, records)
            if prior is not None:
                return prior
        cli = find_cli()
        domain = gui_domain()
        record = {
            'id': request['id'], 'hash': identity, 'status': 'unconfirmed',
            'baseline': database.execute('SELECT IFNULL(MAX(ROWID), 0) FROM message').fetchone()[0],
            'cli_arguments': CLI_ARGUMENTS,
        }
        append_record(records, record)
        write_journal(journal, records)
        try:
            status, reason = run_agent(database, request, target, record, journal, records, cli, domain)
            if status != 'confirmed' and observe(database, request, target, record):
                status, reason = 'confirmed', None
            record['status'] = status
            if reason:
                record['reason'] = reason
            write_journal(journal, records)
            return status, reason, record.get('message_guid')
        except (OSError, sqlite3.Error, subprocess.SubprocessError):
            return 'unconfirmed', 'receipt_unavailable', None


def main():
    os.umask(0o077)
    args = sys.argv[1:]
    if args and args[0] == '--worker':
        if sys.platform == 'darwin' and len(args) == 2:
            with contextlib.suppress(OSError):
                agent_worker(Path(args[1]))
        return
    request_id = ''
    try:
        request = read_input() if not args else None
        if isinstance(request, dict):
            request_id = nonce(request.get('id'))
        if sys.platform != 'darwin':
            raise Rejected('not_macos')
        if args == ['--probe']:
            result = probe()
        elif args:
            raise Rejected('invalid_request')
        else:
            result = response(request_id, *operation(request))
    except Rejected as error:
        result = response(request_id, 'rejected', str(error))
    except (ValueError, UnicodeError):
        result = response(request_id, 'rejected', 'invalid_request')
    except sqlite3.Error:
        result = response(request_id, 'rejected', 'database_unavailable')
    except (OSError, subprocess.SubprocessError, KeyError, TypeError):
        result = response(request_id, 'rejected', 'helper_unavailable')
    print(json.dumps(result, separators=(',', ':')), flush=True)


if __name__ == '__main__':
    main()
