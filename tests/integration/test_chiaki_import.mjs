import { strict as assert } from 'node:assert'
import { test } from 'node:test'
import { readChiakiHosts, writeChiakiHosts } from '../../src_assets/common/assets/web/chiaki-import.js'

// Synthetic fields exercise the byte escapes emitted by QSettings v2.
const fixture = String.raw`[General]
version=2
[registered_hosts]
1\target=1000100
1\server_nickname=Living room
1\server_mac=@ByteArray(ABC\0\x80\xff)
1\rp_key_type=2
1\rp_regist_key=@ByteArray(12345678\0\0\0\0\0\0\0\0)
1\rp_key="@ByteArray(0123456789ab,\"\\\n)"
1\ap_key=ignored
2\target=1000
`

test('preview one PS5 and preserve all bytes, ignoring unrelated settings', () => {
  const [host] = readChiakiHosts(fixture)
  assert.equal(host.name, 'Living room')
  assert.deepEqual(host.credentials, {
    mac: '4142430080ff', key_type: 2, registration_key: '31323334353637380000000000000000',
    session_key: '3031323334353637383961622c225c0a',
  })
})

test('reject unsupported versions, malformed keys and ambiguous duplicates', () => {
  for (const data of [fixture.replace('version=2', 'version=1'), fixture.replace('ABC', 'AC'), fixture + '1\\target=1000100', fixture.replace('1000100', '42')]) {
    assert.throws(() => readChiakiHosts(data))
  }
})

test('round trip multiple consoles, LAN addresses, escaped bytes and Unicode names', () => {
  const [base] = readChiakiHosts(fixture)
  const hosts = [
    { ...base, name: '@客厅 "A", 🎮', address: '192.0.2.15' },
    { ...base, credentials: { ...base.credentials, mac: '0001020dfeff' }, address: '192.0.2.16' },
  ]
  const ini = writeChiakiHosts(hosts)
  assert.deepEqual(readChiakiHosts(ini), hosts)
  assert.match(ini, /this_profile=Sunshine Console/)
  assert.throws(() => writeChiakiHosts([]))
  assert.throws(() => writeChiakiHosts([{ ...base, credentials: { ...base.credentials, session_key: 'oops' } }]))
})

test('match a manual address by MAC and ignore unregistered address records', () => {
  const records = String.raw`[manual_hosts]
1\host=192.0.2.2
1\registered=false
2\registered_mac=@ByteArray(ABC\0\x80\xff)
2\registered=true
2\host=192.0.2.20
size=2`
  assert.equal(readChiakiHosts(fixture + records)[0].address, '192.0.2.20')
  assert.equal(readChiakiHosts(fixture)[0].address, '')
})
