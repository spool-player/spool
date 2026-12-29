"""Run with python3 + dbus-next on a private dbus-run-session bus."""
import asyncio
import os
import sys

from dbus_next import Message, MessageType, Variant
from dbus_next.aio import MessageBus
from dbus_next.constants import NameFlag, RequestNameReply


async def main():
    bus = await MessageBus().connect()
    root = '/org/freedesktop/secrets'
    item = root + '/collection/test/1'
    attrs = {'application': 'spool', 'profile': 'fixture'}
    value = b'original'
    mode = sys.argv[2] if len(sys.argv) > 2 else 'credentials'
    locked = mode != 'credentials'
    prompts = 0
    prompt = root + '/prompt/1'
    started = asyncio.Event()

    def handle(call):
        nonlocal value, prompts, locked
        if call.message_type != MessageType.METHOD_CALL:
            return None

        def reply(signature='', *body):
            return Message.new_method_return(call, signature, list(body))

        if call.member == 'GetAll':
            return reply('a{sv}', {'Locked': Variant('b', locked), 'Attributes': Variant('a{ss}', attrs)})
        if call.member == 'OpenSession':
            if call.body[0] != 'plain':
                return Message.new_error(call, 'org.freedesktop.DBus.Error.NotSupported', 'plain only')
            return reply('vo', Variant('s', ''), root + '/session/1')
        if call.member == 'SearchItems':
            items = [item] if call.body[0].items() <= attrs.items() else []
            if mode == 'dismiss' and call.body[0].get('profile') == 'second':
                items = [root + '/collection/test/2']
            return reply('aoao', [], items) if locked else reply('aoao', items, [])
        if call.member == 'Unlock':
            if not locked:
                return reply("aoo", [item], "/")
            return reply('aoo', [], prompt)
        if call.member == 'Prompt':
            prompts += 1
            started.set()

            def complete():
                nonlocal locked
                locked = mode != 'slow'
                bus.send(Message.new_signal(prompt, 'org.freedesktop.Secret.Prompt', 'Completed',
                    'bv', [locked, Variant('ao', [] if locked else [item])]))

            if mode != 'shutdown':
                asyncio.get_running_loop().call_later(11 if mode == 'slow' else 0.1, complete)
            return reply()
        if call.member == "Dismiss":
            # A broken service can fail to emit Completed after Dismiss.
            return reply()
        if call.member == 'CreateItem':
            assert call.body[0]['org.freedesktop.Secret.Item.Attributes'].value == attrs
            value = call.body[1][2]
            if value == b'corrupt':
                value = b'cut'
            return reply('oo', item, '/')
        if call.member == 'GetSecrets':
            return reply('a{o(oayays)}', {item: [call.body[1], b'', value, 'text/plain']})
        if call.member == 'Close':
            return reply()
        raise AssertionError(call.member)

    bus.add_message_handler(handle)
    owner = await bus.request_name('org.freedesktop.secrets', NameFlag.DO_NOT_QUEUE)
    assert owner == RequestNameReply.PRIMARY_OWNER
    child = await asyncio.create_subprocess_exec(sys.argv[1], mode, stdin=asyncio.subprocess.PIPE,
        env=dict(os.environ, SPOOL_TEST_SECRET_SERVICE=str(os.getpid())))
    if mode == 'shutdown':
        await asyncio.wait_for(started.wait(), 10)
        child.stdin.write(b'q')
    result = await asyncio.wait_for(child.wait(), 25)
    assert prompts == (0 if mode == 'credentials' else 1), prompts
    raise SystemExit(result)


asyncio.run(main())
