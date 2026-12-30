"""Run with python3 + dbus-next on a private, activation-free session bus."""
import asyncio
import os
import sys

from dbus_next import Message, MessageType, Variant
from dbus_next.aio import MessageBus
from dbus_next.constants import NameFlag, RequestNameReply


async def main():
    root = '/org/freedesktop/secrets'
    collection = root + '/collection/test'
    item = collection + '/1'
    other = root + '/collection/other/1'
    attrs = {'application': 'spool', 'profile': 'fixture'}
    mode = sys.argv[2]
    values = {item: b'original'}
    if mode in ('duplicates', 'undeletable'):
        values = {other: b'old', **values}
    if mode == 'other-locked':
        values = {other: b'original'}
    accept = mode in ('missing-first', 'missing-last', 'no-default', 'other-locked', 'slow')
    locked = accept or mode in ('dismiss', 'shutdown', 'manual', 'retry', 'empty')
    prompts = searches = aliases = 0
    clients = set()
    prompt = root + '/prompt/1'
    started = asyncio.Event()
    errors = []

    def handle(call):
        nonlocal prompts, locked, searches, aliases
        if call.message_type != MessageType.METHOD_CALL:
            return None
        clients.add(call.sender)

        def reply(signature='', *body):
            return Message.new_method_return(call, signature, list(body))

        if call.member == 'GetAll':
            is_locked = locked and not (mode == 'other-locked' and call.path == collection)
            if mode == 'undeletable' and call.path == other:
                is_locked = True
            return reply('a{sv}', {'Locked': Variant('b', is_locked), 'Attributes': Variant('a{ss}', attrs)})
        if call.member == 'ReadAlias':
            aliases += 1
            return reply('o', '/' if mode == 'no-default' else collection)
        if call.member == 'OpenSession':
            if call.body[0] != 'plain':
                return Message.new_error(call, 'org.freedesktop.DBus.Error.NotSupported', 'plain only')
            return reply('vo', Variant('s', ''), root + '/session/1')
        if call.member == 'SearchItems':
            searches += 1
            items = list(values) if call.body[0].items() <= attrs.items() else []
            if mode == 'empty':
                items = []
            if mode == 'dismiss' and call.body[0].get('profile') == 'second':
                items = [collection + '/2']
            if mode == 'undeletable' and items:
                return reply('aoao', [item], [other])
            return reply('aoao', [], items) if locked else reply('aoao', items, [])
        if call.member == 'Unlock':
            if not locked:
                return reply('aoo', call.body[0], '/')
            return reply('aoo', [], prompt)
        if call.member == 'Prompt':
            prompts += 1
            started.set()

            def complete():
                nonlocal locked
                locked = not (accept or (mode == 'manual' and prompts == 2))
                bus.send(Message.new_signal(prompt, 'org.freedesktop.Secret.Prompt', 'Completed',
                    'bv', [locked, Variant('ao', [] if locked else [*values, collection])]))

            if mode != 'shutdown':
                asyncio.get_running_loop().call_later(11 if mode == 'slow' else 0.1, complete)
            return reply()
        if call.member == 'Dismiss':
            return reply()
        if call.member == 'CreateItem':
            if mode == 'budget':
                started.set()
                return True
            if locked:
                return Message.new_error(call, 'org.freedesktop.Secret.Error.IsLocked', 'locked')
            assert call.body[0]['org.freedesktop.Secret.Item.Attributes'].value == attrs
            value = call.body[1][2]
            values[item] = b'cut' if value == b'corrupt' else value
            return reply('oo', item, '/')
        if call.member == 'GetSecrets':
            return reply('a{o(oayays)}', {key: [call.body[1], b'', values[key], 'text/plain']
                                         for key in call.body[0] if key in values})
        if call.member == 'Delete':
            if mode == 'undeletable' and call.path == other:
                started.set()
                return Message.new_error(call, 'org.freedesktop.Secret.Error.IsLocked', 'locked')
            del values[call.path]
            return reply('o', '/')
        if call.member == 'Close':
            return reply()
        errors.append(call.member)
        return Message.new_error(call, 'org.freedesktop.DBus.Error.UnknownMethod', 'unexpected')

    async def start():
        bus = await MessageBus().connect()
        bus.add_message_handler(handle)
        owner = await bus.request_name('org.freedesktop.secrets', NameFlag.DO_NOT_QUEUE)
        assert owner == RequestNameReply.PRIMARY_OWNER
        return bus

    fixture = await MessageBus().connect()
    assert await fixture.request_name('org.spool.Fixture') == RequestNameReply.PRIMARY_OWNER
    if mode != 'late':
        bus = await start()
    child = await asyncio.create_subprocess_exec(sys.argv[1], mode, stdin=asyncio.subprocess.PIPE,
        stdout=asyncio.subprocess.PIPE, env=dict(os.environ, SPOOL_TEST_SECRET_SERVICE=str(os.getpid())))
    if mode == 'shutdown':
        await asyncio.wait_for(started.wait(), 10)
        child.stdin.write(b'q')
    if mode in ('restart', 'late', 'retry', 'duplicates', 'manual'):
        assert await asyncio.wait_for(child.stdout.readline(), 10) == b'next\n'
        if mode == 'manual':
            assert prompts == 1 and locked
        if mode == 'restart':
            bus.disconnect()
            await bus.wait_for_disconnect()
        if mode in ('restart', 'late'):
            bus = await start()
        if mode == 'retry':
            locked = False
        if mode == 'duplicates':
            assert other in values
        child.stdin.write(b'y')
    result = await asyncio.wait_for(child.wait(), 5 if mode == 'budget' else 25)
    assert not errors, errors
    assert len(clients) == 1, len(clients)
    one_prompt = accept or mode in ('shutdown', 'dismiss', 'retry', 'empty')
    assert prompts == (2 if mode == 'manual' else int(one_prompt)), prompts
    if mode == 'undeletable':
        assert started.is_set() and values == {item: b'saved', other: b'old'}
    if mode == 'empty':
        assert searches == 0, searches
    if mode == 'budget':
        assert started.is_set()
    if mode in ('manual', 'retry', 'after-quit', 'duplicates'):
        assert values == {item: b'saved'}
    if mode == 'retry':
        assert aliases
    if mode in ('restart', 'late'):
        assert not values
    raise SystemExit(result)


asyncio.run(main())
