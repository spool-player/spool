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

    def handle(call):
        nonlocal value
        if call.message_type != MessageType.METHOD_CALL:
            return None

        def reply(signature='', *body):
            return Message.new_method_return(call, signature, list(body))

        if call.member == 'GetAll':
            return reply('a{sv}', {'Locked': Variant('b', False), 'Attributes': Variant('a{ss}', attrs)})
        if call.member == 'OpenSession':
            if call.body[0] != 'plain':
                return Message.new_error(call, 'org.freedesktop.DBus.Error.NotSupported', 'plain only')
            return reply('vo', Variant('s', ''), root + '/session/1')
        if call.member == 'SearchItems':
            return reply('aoao', [item] if call.body[0].items() <= attrs.items() else [], [])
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
    child = await asyncio.create_subprocess_exec(sys.argv[1], 'credentials',
        env=dict(os.environ, SPOOL_TEST_SECRET_SERVICE=str(os.getpid())))
    raise SystemExit(await child.wait())


asyncio.run(main())
