import load from './digitalkhatt_web.js'

const roles = ['body', 'title', 'basmalah']

// profile: 1 for New Madinah, 2 for Old Madinah
export async function create(font, profile, options) {
  const m = await load(options)
  const view = () => new DataView(m.HEAPU8.buffer)
  const room = size => {
    const at = m._malloc(size)
    if (!at) throw new Error('Out of memory')
    m.HEAPU8.fill(0, at, at + size)
    return at
  }
  const scratch = room(64), out = room(4)
  const check = status => { if (status) throw new Error(m.UTF8ToString(m._dk_status_message(status))) }
  const made = call => { check(call(out)); return view().getUint32(out, true) }

  const bytes = new Uint8Array(font), data = room(bytes.length)
  m.HEAPU8.set(bytes, data)
  let engine
  try { engine = made(p => m._dk_engine_create_from_memory_for_profile_v1(data, bytes.length, profile, p)) }
  finally { m._free(data) }

  const read = call => {
    view().setUint32(scratch, 64, true)
    check(call(scratch))
    return view()
  }

  // lines: [{text, width, role}], width 0 for the natural width
  function shape(lines, pageWidth = 25000) {
    const held = [], records = room(36 * lines.length || 1), settings = room(20)
    let page = 0
    try {
      ;[20, profile, 0, pageWidth, 36].forEach((n, i) => view().setUint32(settings + 4 * i, n, true))
      lines.forEach(({ text, width, role = 'body' }, i) => {
        const at = room(2 * text.length || 1), r = records + 36 * i
        held.push(at)
        for (let k = 0; k < text.length; k++) m.HEAPU16[at / 2 + k] = text.charCodeAt(k)
        const v = view()
        v.setUint32(r, 36, true)
        v.setUint32(r + 8, at, true)
        v.setUint32(r + 16, text.length, true)
        v.setInt32(r + 24, Math.round(width), true)
        v.setUint32(r + 28, roles.indexOf(role), true)
        v.setUint32(r + 32, width > 0 ? 1 : 0, true)
      })
      page = made(p => m._dk_engine_shape_page_utf16_v1(engine, settings, records, lines.length, p))
      return lines.map((_, i) => {
        const v = read(p => m._dk_page_get_line_v1(page, i, p)), f = k => v.getFloat64(scratch + 16 + 8 * k, true)
        const line = { origin: f(0), desired: f(1), width: f(2), scale: f(3), xScale: f(4), glyphs: [] }
        const count = v.getUint32(scratch + 56, true)
        for (let j = 0; j < count; j++) {
          const v = read(p => m._dk_page_get_glyph_v1(page, i, j, p)), u = k => v.getUint32(scratch + 4 * k, true)
          const d = k => v.getFloat64(scratch + 16 + 8 * k, true)
          line.glyphs.push({ id: u(1), cluster: u(2), ax: d(0), ay: d(1), dx: d(2), dy: d(3), left: d(4), right: d(5) })
        }
        return line
      })
    } finally {
      if (page) m._dk_page_destroy(page)
      for (const p of [...held, records, settings]) m._free(p)
    }
  }

  let ops
  const on = (name, n) => m.addFunction((_, ...a) => { ops.push(name + a.join(' ')); return 0 }, 'ii' + 'f'.repeat(n))
  const sink = room(28)
  ;[28, 0, on('M', 2), on('L', 2), on('Q', 4), on('C', 6), on('Z', 0)].forEach((n, i) => view().setUint32(sink + 4 * i, n, true))

  function path(id, left = 0, right = 0) {
    ops = []
    const v = view()
    ;[32, id, 0, 0].forEach((n, i) => v.setUint32(scratch + 4 * i, n, true))
    v.setFloat64(scratch + 16, left, true)
    v.setFloat64(scratch + 24, right, true)
    check(m._dk_engine_emit_glyph_outline_v1(engine, scratch, sink))
    return ops.join('')
  }

  return { shape, path, destroy: () => m._dk_engine_destroy(engine) }
}
