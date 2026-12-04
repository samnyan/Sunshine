/** @brief Decode Qt INI escapes, including variable-width escapes from QSettings. */
function unescapeQt(text) {
  const escapes = { a: 7, b: 8, f: 12, n: 10, r: 13, t: 9, v: 11, '\\': 92, '"': 34 }
  return text.replace(/\\(x[\da-fA-F]+|[0-7]+|.)/g, (_, escape) => {
    if (Object.hasOwn(escapes, escape)) return String.fromCharCode(escapes[escape])
    const hex = escape.startsWith('x')
    if (!hex && !/^[0-7]+$/.test(escape)) throw new Error('Invalid Qt escape')
    const value = parseInt(hex ? escape.slice(1) : escape, hex ? 16 : 8)
    if (!Number.isInteger(value) || value > 0xffff) throw new Error('Invalid Qt escape')
    return String.fromCharCode(value)
  })
}

/** @brief Decode a QSettings string, retaining literal at signs used in device labels. */
function stringValue(value = '') {
  const raw = value.startsWith('"') && value.endsWith('"') ? value.slice(1, -1) : value
  const decoded = unescapeQt(raw)
  return decoded.startsWith('@@') ? decoded.slice(1) : decoded
}

/** @brief Decode a Qt QByteArray into a fixed-width hexadecimal value. */
function bytes(value, size) {
  const raw = stringValue(value)
  if (!raw.startsWith('@ByteArray(') || !raw.endsWith(')')) throw new Error('Invalid byte array')
  const data = raw.slice(11, -1)
  if (data.length !== size || /[^\x00-\xff]/.test(data)) throw new Error('Invalid field length')
  return Array.from(data, (c) => c.charCodeAt(0).toString(16).padStart(2, '0')).join('')
}

/** @brief Read registered PS5 keys and link manual LAN addresses by console MAC, as chiaki-ng does. */
export function readChiakiHosts(text) {
  let section = '',
    version = ''
  const registered = new Map(),
    manual = new Map()
  for (const line of text.replace(/^\uFEFF/, '').split(/\r?\n/)) {
    const group = /^\[([^\]]+)\]\s*$/.exec(line)
    if (group) {
      section = group[1]
      continue
    }
    if (section === 'General' && line.startsWith('version=')) version = line.slice(8).trim()
    if (section !== 'registered_hosts' && section !== 'manual_hosts') continue
    const field =
      /^(\d+)\\(target|server_nickname|server_mac|rp_regist_key|rp_key|rp_key_type|host|registered|registered_mac)=(.*)$/.exec(
        line,
      )
    if (!field) continue
    const rows = section === 'registered_hosts' ? registered : manual
    if (!rows.has(field[1])) rows.set(field[1], {})
    const row = rows.get(field[1])
    if (Object.hasOwn(row, field[2])) throw new Error('Duplicate settings field')
    row[field[2]] = field[3]
  }
  if (version !== '2') throw new Error('Unsupported Chiaki settings version')
  const addresses = new Map()
  for (const row of manual.values()) {
    if (row.registered !== 'true' || !row.host) continue
    const mac = bytes(row.registered_mac, 6)
    if (!addresses.has(mac)) addresses.set(mac, stringValue(row.host))
  }
  const hosts = []
  for (const row of registered.values()) {
    if (row.target !== '1000100') continue
    if (!/^\d+$/.test(row.rp_key_type) || Number(row.rp_key_type) > 0xffffffff)
      throw new Error('Invalid key type')
    const mac = bytes(row.server_mac, 6)
    hosts.push({
      name: stringValue(row.server_nickname) || mac,
      address: addresses.get(mac) || '',
      credentials: {
        mac,
        key_type: Number(row.rp_key_type),
        registration_key: bytes(row.rp_regist_key, 16),
        session_key: bytes(row.rp_key, 16),
      },
    })
  }
  if (!hosts.length) throw new Error('No registered PS5 in export')
  return hosts
}

/** @brief Quote every UTF-16 code unit to preserve Qt 5 and Qt 6 string and INI syntax. */
function qtString(value) {
  const text = value.startsWith('@') ? '@' + value : value
  return (
    '"' +
    text
      .split('')
      .map((c) => '\\x' + c.charCodeAt(0).toString(16))
      .join('') +
    '"'
  )
}

/** @brief Write fixed binary fields without allowing a following digit to extend the previous escape. */
function byteArray(hex, length) {
  if (hex.length !== length * 2 || !/^[0-9a-f]+$/i.test(hex)) throw new Error('Invalid key length')
  return (
    '@ByteArray(' +
    hex
      .match(/../g)
      .map((byte) => '\\x' + byte)
      .join('') +
    ')'
  )
}

/** @brief Write an importable dedicated chiaki-ng profile containing the registered consoles and LAN targets. */
export function writeChiakiHosts(hosts) {
  if (!hosts.length) throw new Error('No registered PS5 to export')
  const registered = ['[registered_hosts]', `size=${hosts.length}`]
  const manual = ['[manual_hosts]', `size=${hosts.length}`]
  hosts.forEach(({ name, address, credentials }, index) => {
    const prefix = `${index + 1}\\`
    const mac = byteArray(credentials.mac, 6)
    registered.push(
      prefix + 'target=1000100',
      prefix + 'server_nickname=' + qtString(name),
      prefix + 'server_mac=' + mac,
      prefix + 'rp_regist_key=' + byteArray(credentials.registration_key, 16),
      prefix + 'rp_key=' + byteArray(credentials.session_key, 16),
      prefix + 'rp_key_type=' + credentials.key_type,
    )
    manual.push(
      prefix + 'id=' + index,
      prefix + 'registered=true',
      prefix + 'registered_mac=' + mac,
      prefix + 'host=' + address,
    )
  })
  return [
    '[General]',
    'version=2',
    '',
    '[settings]',
    'this_profile=Sunshine Console',
    'hw_decoder=auto',
    '',
    ...registered,
    '',
    ...manual,
    '',
  ].join('\n')
}
