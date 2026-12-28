const $ = id => document.getElementById(id)
const enc = encodeURIComponent

// ------------------------------------------------------------------ helpers

/** An element. Text is always added as text, as much of it comes from devices. */
function el(tag, props = {}, ...children) {
  const { class: cls, ...rest } = props
  const e = Object.assign(document.createElement(tag), rest)
  if (cls) e.className = cls
  e.append(...children.flat(Infinity).filter(c => c != null && c !== false))
  return e
}

class Failed extends Error {
  constructor(problem, status) {
    super(problem.error || `HTTP ${status}`)
    this.kind = problem.kind
    this.build = problem.build
  }
}

async function request(method, path, body) {
  const options = { method, headers: { 'X-Espet': '1' } }
  if (body !== undefined) options.body = body instanceof Blob ? body : JSON.stringify(body)
  let r
  try {
    r = await fetch(`/api/${path}`, options)
  } catch {
    throw new Failed({ error: '`espet gui` is not running any more.' })
  }
  if (!r.ok) throw new Failed(await r.json().catch(() => ({})), r.status)
  return r
}
const api = async (method, path, body) => (await request(method, path, body)).json()

async function download(path) {
  const r = await request('GET', path)
  const name = r.headers.get('Content-Disposition').match(/filename="(.*)"/)[1]
  const url = URL.createObjectURL(await r.blob())
  el('a', { href: url, download: name }).click()
  setTimeout(() => URL.revokeObjectURL(url), 10000)
}

function ask(question, action) {
  $('question').textContent = question
  $('yes').textContent = action
  $('ask').returnValue = 'no'
  $('ask').showModal()
  return new Promise(resolve => { $('ask').onclose = () => resolve($('ask').returnValue === 'yes') })
}

/** Where the outcome of an action is shown. */
function outcome() {
  const box = el('div', { role: 'status', hidden: true })
  box.say = (text, kind = 'good') => {
    box.hidden = !text
    box.className = `notice ${kind}`
    box.replaceChildren(text)
  }
  return box
}

/** Runs `work` with the button disabled, and shows its text or error in `out`. */
async function act(button, out, work) {
  button.disabled = true
  out.say('')
  try {
    const text = await work()
    if (text) out.say(text)
  } catch (e) {
    out.say(e.message, 'bad')
    if (e.kind === 'NoElf') out.append(elfPicker(e.build, () => { out.say(''); button.click() }))
  } finally {
    button.disabled = false
  }
}

function action(label, out, work, cls = '') {
  const b = el('button', { type: 'button', class: cls }, label)
  b.onclick = () => act(b, out, work)
  return b
}

function form(out, work, ...children) {
  const f = el('form', {}, children)
  f.onsubmit = e => { e.preventDefault(); act(e.submitter ?? f.querySelector('button.go'), out, work) }
  return f
}

/** Asks for the ELF file of a build that is not archived. */
function elfPicker(build, done) {
  const out = outcome()
  const file = el('input', { type: 'file', accept: '.elf' })
  file.onchange = async () => {
    try {
      await api('POST', `elf?build=${enc(build)}`, file.files[0])
      done()
    } catch (e) { out.say(e.message, 'bad') }
  }
  return el('label', {}, 'ELF file of this firmware, from its build folder', file, out)
}

const card = (title, ...children) => el('section', { class: 'card' }, title && el('h2', {}, title), children)
const field = (label, input, help) => el('label', {}, label, input, help && el('small', {}, help))
const check = (label, props = {}) => {
  const input = el('input', { type: 'checkbox', ...props })
  return [el('label', { class: 'check' }, input, label), input]
}
const text = (props = {}) => el('input', { autocapitalize: 'off', spellcheck: false, autocomplete: 'off', ...props })
const secret = (props = {}) => el('input', { type: 'password', autocomplete: 'new-password', ...props })

function table(columns, rows) {
  const cls = c => (c.number ? 'number' : '')
  return el('div', { class: 'scroll' }, el('table', {},
    el('thead', {}, el('tr', {}, columns.map(c => el('th', { class: cls(c) }, c.title)))),
    el('tbody', {}, rows.map(r => el('tr', {}, columns.map(c => el('td', { class: cls(c) }, c.cell(r) ?? '')))))))
}

function duration(s) {
  const units = [['d', 86400], ['h', 3600], ['min', 60], ['s', 1]]
  const at = Math.max(0, units.findIndex(([, n]) => s >= n))
  return s < 1 ? '0 s' : units.slice(at, at + 2).map(([u, n], i) => `${Math.floor(i ? (s % units[at][1]) / n : s / n)} ${u}`).join(' ')
}
const kilobytes = n => `${(n / 1024).toFixed(0)} KB`

// ------------------------------------------------------------ pages and polls

let page = { over: true }  // replaced when another page opens, which ends the polls of this one

/** Repeats `work` while the page is open and visible, never two at a time. */
async function poll(seconds, work) {
  const mine = page
  while (!mine.over) {
    if (!document.hidden) await work(() => mine.over)
    await new Promise(r => setTimeout(r, seconds * 1000))
  }
}

function open() {
  page.over = true
  page = { over: false }
  const [, first, name, tab] = location.hash.split('/')
  const main = $('page')
  main.replaceChildren()
  document.title = 'espet'
  if (first === 'device' && name) devicePage(main, decodeURIComponent(name), tab || 'overview')
  else ({ setup: setupPage, firmware: firmwarePage, defaults: defaultsPage }[first] ?? homePage)(main)
  mark()
}

function mark() {
  const [, first, name] = location.hash.split('/')
  for (const a of document.querySelectorAll('#devices a[href^="#/device/"], .links a')) {
    const [, f, n] = a.getAttribute('href').split('/')
    if (f === first && n === (f === 'device' ? name : undefined)) a.setAttribute('aria-current', 'page')
    else a.removeAttribute('aria-current')
  }
}

// ------------------------------------------------------------------ devices

let found = null  // the last search: {devices, problems}

function where(d) {
  if (d.host) return d.host
  if (d.setup_ap) return 'waiting for setup'
  return d.mqtt ? 'MQTT only' : 'offline'
}

function listDevices() {
  const list = found.devices.map(d => el('a', { href: d.host || d.mqtt !== null ? `#/device/${enc(d.id)}` : '#/setup' },
    d.id, el('small', { class: d.host || d.mqtt ? '' : 'warn' }, [where(d), d.version].filter(Boolean).join(' · '))))
  $('devices').replaceChildren(...(list.length ? list : [el('p', { class: 'soft' }, 'None found.')]))
  mark()
}

async function search() {
  const b = $('scan')
  if (b.disabled) return
  b.disabled = true
  b.textContent = 'Searching…'
  try {
    found = await api('GET', 'devices')
    listDevices()
    dispatchEvent(new Event('found'))
  } catch (e) {
    $('devices').replaceChildren(el('p', { class: 'bad' }, e.message))
  }
  b.disabled = false
  b.textContent = 'Search'
}

function whenFound(show) {
  const mine = page
  const update = () => (mine.over ? removeEventListener('found', update) : show(found))
  addEventListener('found', update)
  if (found) update()
}

function homePage(main) {
  const body = el('div', { class: 'card' }, el('p', { class: 'soft' }, 'Searching the network, the broker and for devices in setup mode…'))
  main.append(el('h1', {}, 'Devices'), body)
  whenFound(({ devices, problems }) => body.replaceChildren(
    devices.length ? table([
      { title: 'Device', cell: d => (d.host || d.mqtt !== null ? el('a', { href: `#/device/${enc(d.id)}` }, d.id) : d.id) },
      { title: 'Project', cell: d => d.project },
      { title: 'Version', cell: d => d.version },
      { title: 'State', cell: d => d.state },
      { title: 'Address', cell: d => d.host },
      { title: 'MQTT', cell: d => ({ true: 'online', false: 'offline' })[d.mqtt] },
      { title: '', cell: d => d.setup_ap && el('a', { href: '#/setup' }, 'Set up') },
    ], devices) : el('p', {}, 'No devices found. A new one needs to be ', el('a', { href: '#/setup' }, 'set up'), ' first.'),
    ...problems.map(p => el('p', { class: 'notice warn' }, p))))
}

// -------------------------------------------------------------- one device

const TABS = {
  overview: ['Overview', overviewTab], settings: ['Settings', settingsTab], commands: ['Commands', commandsTab], wifi: ['WiFi', wifiTab],
  log: ['Log', logTab], update: ['Update', updateTab], trace: ['Trace', traceTab], crash: ['Crash', crashTab],
}

function devicePage(main, name, tab) {
  document.title = `${name} · espet`
  const body = el('div', { class: 'contents' })
  main.append(
    el('h1', {}, name),
    el('nav', { class: 'tabs' }, Object.entries(TABS).map(([key, [label]]) => {
      const a = el('a', { href: `#/device/${enc(name)}/${key}` }, label)
      if (key === tab) a.setAttribute('aria-current', 'page')
      return a
    })), body)
  ;(TABS[tab] ?? TABS.overview)[1](body, name, `devices/${enc(name)}`)
}

/** Shows `load()`'s elements, or its error with a way to try again. */
async function show(box, load) {
  const mine = page
  box.replaceChildren(el('p', { class: 'soft' }, 'Loading…'))
  try {
    const content = await load()
    if (!mine.over) box.replaceChildren(...[content].flat().filter(Boolean))
  } catch (e) {
    if (mine.over) return
    const again = el('button', { type: 'button', onclick: () => show(box, load) }, 'Try again')
    box.replaceChildren(el('div', { class: 'notice bad' }, e.message), el('div', { class: 'buttons' }, again))
  }
}

function overviewTab(body, name, dev) {
  const problem = outcome(), alerts = el('div', { class: 'contents' }), facts = el('div', { class: 'columns' }), out = outcome(), tasks = el('div')
  const run = (command, done) => async () => { await api('POST', `${dev}/cmd/${command}`, {}); return done }
  const danger = (label, question, command, done) =>
    action(label, out, async () => ((await ask(question, label)) ? run(command, done)() : ''), 'danger')
  const rollback = danger('Roll back', `Return ${name} to its previous firmware?`, 'rollback', 'Restarting into the previous firmware.')
  const measure = action('Measure CPU use', out, async () => {
    const rows = await api('GET', `${dev}/tasks`)
    tasks.replaceChildren(table([
      { title: 'Task', cell: t => t.name },
      { title: 'Priority', number: true, cell: t => t.priority },
      { title: 'Stack free', number: true, cell: t => t.stack_free },
      { title: 'CPU', number: true, cell: t => `${t.cpu_percent.toFixed(2)} %` },
    ], rows), el('p', { class: 'soft' }, 'Over 3 seconds, as a share of one core.'))
  })
  body.append(problem, alerts, facts,
    card('Actions', el('div', { class: 'buttons' },
      action('Identify', out, run('identify', 'The device shows itself, if its app supports this.')),
      action('Open setup network', out, run('open-setup', 'Open for 10 minutes.')),
      action('Restart', out, run('reboot', 'Restarting.')), rollback,
      danger('Erase app settings', `Erase the app settings of ${name}? WiFi and MQTT are kept.`, 'clear-app', 'App settings erased. Restarting.'),
      danger('Factory reset', `Erase everything on ${name}? It will need to be set up again.`, 'factory-reset', 'Erased. The device restarts in setup mode.')), out),
    card('Tasks', el('div', { class: 'buttons' }, measure), tasks))

  const facts_ = (title, rows) => card(title, el('dl', {}, rows.filter(([, v]) => v != null && v !== '').flatMap(([k, v]) => [el('dt', {}, k), el('dd', {}, v)])))
  const yes = (v, good, bad) => el('span', { class: v ? 'good' : 'warn' }, v ? good : bad)
  poll(4, async over => {
    let i
    try { i = await api('GET', `${dev}/info`) } catch (e) { if (!over()) problem.say(e.message, 'bad'); return }
    if (over()) return
    problem.say('')
    const { wifi = {}, mqtt = {}, ota = {} } = i
    rollback.disabled = ota.can_rollback === false
    alerts.replaceChildren(...[
      i.safe_mode && el('p', { class: 'notice bad' }, 'Safe mode: the app kept crashing and is not running. Restart to try it again.'),
      i.coredump && el('p', { class: 'notice warn' }, 'A crash was saved. ', el('a', { href: `#/device/${enc(name)}/crash` }, 'Show it')),
      i.setup_open && el('p', { class: 'notice warn' }, 'The setup network is open.'),
    ].filter(Boolean))
    facts.replaceChildren(
      facts_('Firmware', [
        ['Name', i.name !== i.id && i.name], ['Project', i.project], ['Version', i.version],
        ['Status', 'confirmed' in ota && yes(ota.confirmed, 'confirmed', 'not confirmed yet')],
        ['Previous', ota.can_rollback && ota.other_version], ['Slot', ota.slot], ['Chip', i.chip], ['Build', el('code', {}, i.build_id ?? '')],
      ].filter(([, v]) => v !== false)),
      facts_('Network', [
        ['State', i.state], ['WiFi', wifi.connected ? wifi.ssid : yes(false, '', 'not connected')], ['Address', wifi.ip],
        ['Signal', wifi.connected && wifi.rssi != null ? `${wifi.rssi} dBm` : null], ['MAC', wifi.mac],
        ['MQTT', mqtt.configured ? yes(mqtt.connected, 'connected', 'not connected') : 'off'],
      ]),
      facts_('Health', [
        ['Running for', i.uptime_s != null ? duration(i.uptime_s) : null], ['Last restart', i.reset_reason?.replaceAll('_', ' ')],
        ['Crashes in a row', i.crashes], ['Free memory', i.heap_free != null ? kilobytes(i.heap_free) : null],
        ['Lowest ever', i.heap_min != null ? kilobytes(i.heap_min) : null],
      ]))
  })
}

/** An input for a setting or argument. `read()` is undefined while it is empty and unchanged. */
function editor(d, value) {
  if (d.type === 'bool') {
    const input = el('input', { type: 'checkbox', checked: value === true })
    return { input, read: () => input.checked }
  }
  const number = d.type === 'int' || d.type === 'float'
  const input = d.secret || /password/.test(d.name ?? '') ? secret() : text()
  if (number) Object.assign(input, { type: 'number', step: d.type === 'int' ? '1' : 'any' }, d.min != null && { min: d.min }, d.max != null && { max: d.max })
  input.value = value ?? ''
  // As text, since a number may have more digits than one here. The device converts it.
  return { input, read: () => input.value }
}

function settingsTab(body, name, dev) {
  show(body, async () => {
    const [config, schema] = await Promise.all([api('GET', `${dev}/config`), api('GET', `${dev}/schema`)])
    return settingsForm(config, schema?.settings ?? guess(config), !schema)
  })

  function guess(config) {
    const type = v => ({ boolean: 'bool', number: 'float' })[typeof v] ?? 'string'
    return [
      ...['app', 'framework'].flatMap(group => Object.entries(config[group]).map(([key, v]) => ({ key, group, type: type(v), help: '' }))),
      ...Object.keys(config.secrets).map(key => ({ key, group: 'framework', type: 'string', secret: true, help: '' })),
    ]
  }

  function settingsForm(config, settings, guessed) {
    const values = { ...config.framework, ...config.app }, out = outcome(), fields = []
    const reload = async c => { body.replaceChildren(...settingsForm(c, settings, guessed)) }
    const row = d => {
      const set = config.secrets[d.key]
      const e = editor(d, d.secret ? '' : values[d.key])
      e.input.id = `set-${d.key}`
      if (d.secret) e.input.placeholder = set ? 'saved, not shown' : 'not set'
      const before = e.read()
      const line = el('div', { class: 'field' },
        el('div', {}, el('label', { htmlFor: e.input.id, class: 'mono' }, d.key), el('small', {}, d.help)), e.input,
        el('button', { type: 'button', class: 'small', title: d.secret ? 'Remove it' : 'default' in d ? `Default: ${JSON.stringify(d.default)}` : '',
          onclick: ev => act(ev.target, out, async () => {
            const c = await api('PATCH', `${dev}/config`, { [d.key]: null })
            await reload(c)
            body.querySelector('[role=status]').say(`${d.key} is back to its default. Other unsaved changes were dropped.`)
          }) }, 'Reset'))
      e.input.addEventListener('input', () => line.classList.toggle('changed', e.read() !== before))
      fields.push({ key: d.key, e, before })
      return line
    }
    const group = (g, title) => {
      const own = settings.filter(d => d.group === g)
      return own.length ? el('fieldset', {}, el('legend', {}, title), own.map(row)) : null
    }
    const f = form(out, async () => {
      const changed = Object.fromEntries(fields.filter(x => x.e.read() !== x.before).map(x => [x.key, x.e.read()]))
      if (!Object.keys(changed).length) return 'Nothing was changed.'
      await reload(await api('PATCH', `${dev}/config`, changed))
      body.querySelector('[role=status]').say(`Saved ${Object.keys(changed).join(', ')}.`)
    }, group('app', 'App'), group('framework', 'Framework'), out, el('div', { class: 'buttons' }, el('button', { class: 'go' }, 'Save changes')))
    return [el('section', { class: 'card' },
      guessed && el('p', { class: 'soft' }, 'This connection does not describe the settings, so only their names and values are shown.'), f)]
  }
}

// Those with a place elsewhere on the page, or that need a question first.
const ELSEWHERE = new Set(['info', 'config-get', 'config-set', 'wifi-list', 'wifi-scan', 'wifi-add', 'wifi-forget', 'tasks',
  'crash-info', 'clear-coredump', 'rollback', 'clear-app', 'factory-reset', 'reboot', 'identify', 'open-setup'])

function commandsTab(body, name, dev) {
  const run = async (command, args, result) => {
    result.hidden = true
    const r = await api('POST', `${dev}/cmd/${enc(command)}`, args)
    if (!Object.keys(r).length) return 'Done.'
    result.textContent = JSON.stringify(r, null, 2)
    result.hidden = false
  }
  const one = c => {
    const out = outcome(), result = el('pre', { hidden: true })
    const args = c.args.map(a => ({ a, e: editor(a) }))
    for (const { a, e } of args) e.input.required = a.required && a.type !== 'bool'
    // An optional yes or no has a third state: not sent.
    for (const x of args) if (x.a.type === 'bool') {
      const input = el('select', { required: x.a.required }, ['', 'true', 'false'].map(v => el('option', { value: v }, v)))
      x.e = { input, read: () => input.value }
    }
    return card(null, el('div', {}, el('h2', { class: 'mono' }, c.name), el('p', { class: 'soft' }, c.help)),
      form(out, () => run(c.name, Object.fromEntries(args.map(({ a, e }) => [a.name, e.read()]).filter(([, v]) => v !== '')), result),
        args.map(({ a, e }) => field(a.name, e.input, a.help)),
        el('div', { class: 'buttons' }, el('button', { class: 'go' }, 'Run'))), out, result)
  }
  const any = () => {
    const out = outcome(), result = el('pre', { hidden: true })
    const command = text({ required: true }), args = text({ placeholder: '{"value": 4}' })
    return card('Any command', form(out, () => {
      let parsed
      try { parsed = JSON.parse(args.value || '{}') } catch { throw Error('The arguments are not valid JSON.') }
      return run(command.value, parsed, result)
    }, field('Command', command), field('Arguments', args, 'As JSON'), el('div', { class: 'buttons' }, el('button', { class: 'go' }, 'Run'))), out, result)
  }
  show(body, async () => {
    const commands = (await api('GET', `${dev}/schema`))?.commands
    if (!commands) return [el('p', { class: 'soft' }, 'This connection does not list the commands of the device.'), any()]
    const shown = commands.filter(c => !ELSEWHERE.has(c.name))
    return el('div', { class: 'columns' }, shown.map(one))
  })
}

function wifiTab(body, name, dev) {
  const saved = el('div'), out = outcome(), near = el('div'), scanned = outcome()
  const ssid = text({ required: true, maxLength: 32 }), password = secret({ maxLength: 64 })
  const priority = el('input', { type: 'number', min: 0, max: 255, value: 10, required: true })
  const forget = (args, question) => async () => {
    if (!(await ask(question, 'Remove'))) return
    await api('POST', `${dev}/cmd/wifi-forget`, args)
    load()
    return 'Removed.'
  }
  const load = () => show(saved, async () => {
    const { networks } = await api('POST', `${dev}/cmd/wifi-list`, {})
    if (!networks.length) return el('p', {}, 'None.')
    const last = networks.length === 1 ? ' It is the only one, so the device will need to be set up again.' : ''
    return [table([
      { title: 'Network', cell: n => n.ssid }, { title: 'Priority', number: true, cell: n => n.priority },
      { title: '', number: true, cell: n => action('Remove', out, forget({ ssid: n.ssid }, `Remove ${n.ssid} from ${name}?${last}`), 'small danger') },
    ], networks)]
  })
  body.append(
    card('Saved networks', saved, out),
    el('div', { class: 'columns' },
      card('Add a network', el('p', { class: 'soft' }, 'Before replacing a router, add the new network here. Old ones are kept.'),
        form(out, async () => {
          const args = { ssid: ssid.value, priority: Number(priority.value), ...(password.value && { password: password.value }) }
          await api('POST', `${dev}/cmd/wifi-add`, args)
          password.value = ''
          load()
          return `Saved ${args.ssid}.`
        }, field('Name', ssid), field('Password', password, 'Empty for an open network'), field('Priority', priority, 'Higher is tried first'),
          el('div', { class: 'buttons' }, el('button', { class: 'go' }, 'Save network')))),
      card('Networks the device sees', el('div', { class: 'buttons' }, action('Search', scanned, async () => {
        const { networks } = await api('POST', `${dev}/cmd/wifi-scan`, {})
        near.replaceChildren(networks.length ? table([
          { title: 'Network', cell: n => el('button', { type: 'button', class: 'small', onclick: () => { ssid.value = n.ssid; password.focus() } }, n.ssid) },
          { title: 'Signal', number: true, cell: n => `${n.rssi} dBm` }, { title: '', cell: n => n.open && 'open' },
        ], networks) : 'None.')
      })), scanned, near)))
  load()
}

function logTab(body, name, dev) {
  const pre = el('pre', { tabIndex: 0 }), out = outcome(), old = el('pre', { hidden: true }), crashed = outcome()
  const [follow, following] = check('Follow', { checked: true })
  let cursor = '', away = false, wanted = ''  // the build whose ELF file was asked for
  const add = t => {
    const end = pre.scrollTop + pre.clientHeight >= pre.scrollHeight - 8
    pre.append(t)
    if (pre.childNodes.length > 2000) pre.firstChild.remove()
    if (end) pre.scrollTop = pre.scrollHeight
  }
  body.append(
    card('Live', el('div', { class: 'buttons' }, follow, el('button', { type: 'button', class: 'small', onclick: () => pre.replaceChildren() }, 'Clear')), out, pre,
      el('p', { class: 'soft' }, 'The setting log_esp selects how much is kept.')),
    card('Before the last crash', el('div', { class: 'buttons' }, action('Load', crashed, async () => {
      old.textContent = (await api('GET', `${dev}/crash/log`)).text
      old.hidden = false
    })), crashed, old))
  poll(1, async over => {
    if (!following.checked) return
    try {
      const r = await api('GET', `${dev}/log?after=${enc(cursor)}`)
      if (over()) return
      if (r.lost) add(`… ${r.lost} bytes were overwritten before they could be read\n`)
      if (away) out.say('')
      wanted = ''
      away = false
      cursor = r.cursor
      if (r.text) add(r.text)
    } catch (e) {
      if (over()) return
      away = true
      if (e.kind === 'NoElf' && e.build === wanted) return  // keeps the file input as it is
      out.say(e.message, 'bad')
      wanted = e.kind === 'NoElf' ? e.build : ''
      if (wanted) out.append(elfPicker(wanted, () => out.say('')))
    }
  })
}

/** Choice of an image. `read()` uploads what has to be, and returns what identifies it. */
function imagePicker() {
  const file = el('input', { type: 'file', accept: '.bin' }), elf = el('input', { type: 'file', accept: '.elf' })
  const path = text({ placeholder: '/home/me/my-lamp/build/my-lamp.bin', value: localStorage.getItem('image') ?? '' })
  const about = el('p', { class: 'soft' })
  let sent = null
  const describe = i => { about.textContent = `${i.project} ${i.version} for ${i.chip}, ${kilobytes(i.size)}` }
  file.onchange = elf.onchange = () => { sent = null; about.textContent = '' }
  const read = async () => {
    if (file.files[0]) {
      if (!sent) {
        const i = await api('POST', 'upload', file.files[0])
        if (elf.files[0]) await api('POST', `upload?for=${i.upload}`, elf.files[0])
        sent = { upload: i.upload }
        describe(i)
      }
      return sent
    }
    if (!path.value) throw Error('Choose an image first.')
    describe(await api('POST', 'image', { path: path.value }))
    localStorage.setItem('image', path.value)
    return { path: path.value }
  }
  return { read, box: el('fieldset', {},
    field('Image on this PC', path, 'Full path of the .bin file. The ELF file next to it is kept, to explain later crashes.'),
    el('details', {}, el('summary', {}, 'Or choose files'), el('fieldset', {}, field('Image (.bin)', file), field('ELF file (.elf)', elf, 'Optional. It explains later crashes.'))), about) }
}

function updateTab(body, name, dev) {
  const image = imagePicker(), out = outcome(), [force, forced] = check('Allow an image of another project')
  body.append(card('Install firmware', form(out, async () => {
    const started = await api('POST', `${dev}/ota`, { ...(await image.read()), force: forced.checked })
    await finished(started)
    return 'The device confirmed the new firmware.'
  }, image.box, force, el('div', { class: 'buttons' }, el('button', { class: 'go' }, 'Install'))), out,
  el('p', { class: 'soft' }, 'The device returns to its present firmware if the new one crashes or is not healthy within 5 minutes.')))
}

function traceTab(body, name, dev) {
  const out = outcome(), result = el('div', { class: 'contents' }), seconds = el('input', { type: 'number', min: 0, max: 600, value: 5, required: true })
  const record = options => async () => {
    const started = await api('POST', `${dev}/trace`, options())
    const r = await finished(started)
    const format = e => ({ value: `${e.name} = ${e.value}`, begin: `▸ ${e.name}`, end: `◂ ${e.name}`, log: e.value })[e.kind] ?? e.name
    result.replaceChildren(card('Recorded',
      el('p', {}, `${r.total} events and ${r.switches} task switches over ${r.seconds.toFixed(2)} s.`),
      r.lost > 0 && el('p', { class: 'notice warn' }, `${r.lost} bytes were overwritten before they could be read. CONFIG_PET_TRACE_SIZE and CONFIG_PET_LOG_SIZE set the buffer sizes.`),
      el('div', { class: 'buttons' }, action('Save for Perfetto', out, () => download(`jobs/${started.job}/file`)),
        el('span', { class: 'soft' }, 'Open the file at ', el('a', { href: 'https://ui.perfetto.dev', target: '_blank', rel: 'noreferrer' }, 'ui.perfetto.dev'), ' to see everything on a time line.')),
      r.total > r.events.length && el('p', { class: 'soft' }, `The last ${r.events.length} events:`),
      r.events.length > 0 && table([
        { title: 'Time (s)', number: true, cell: e => e.time.toFixed(6) }, { title: 'Task', cell: e => e.task },
        { title: 'Event', cell: format }, { title: 'Source', cell: e => el('code', {}, e.where) },
      ], r.events)))
  }
  body.append(card('Record', form(out, record(() => ({ seconds: Number(seconds.value) })),
    field('Seconds', seconds, '0 shows only what the device has now'),
    el('div', { class: 'buttons' }, el('button', { class: 'go' }, 'Record'), action('Load from the last crash', out, record(() => ({ crash: true }))))), out), result)
}

function crashTab(body, name, dev) {
  const load = () => show(body, async () => {
    const c = await api('GET', `${dev}/crash`)
    if (!c) return card(null, el('p', {}, 'No crash saved.'))
    const out = outcome(), report = el('pre', { hidden: true })
    return card('Last crash',
      el('dl', {}, [['Reason', c.reason || `exception ${c.cause}, address ${c.address}`], ['Task', c.task], ['Build', c.build_id]].flatMap(([k, v]) => [el('dt', {}, k), el('dd', {}, v)])),
      c.warning && el('p', { class: 'notice warn' }, c.warning),
      el('pre', {}, c.lines.join('\n')),
      !c.has_elf && el('div', { class: 'notice warn' }, 'These are only addresses. The ELF file of the firmware that crashed turns them into lines of code.', elfPicker(c.build_id, load)),
      el('div', { class: 'buttons' },
        action('Show every task', out, async () => {
          report.textContent = (await finished(await api('POST', `${dev}/crash/report`, {}))).text
          report.hidden = false
        }),
        action('Save core dump', out, () => download(`${dev}/coredump`)),
        action('Forget crash', out, async () => {
          if (!(await ask(`Erase the saved crash of ${name}?`, 'Forget crash'))) return
          await api('POST', `${dev}/cmd/clear-coredump`, {})
          load()
        }, 'danger')), out, report)
  })
  load()
}

// ------------------------------------------------------------ other pages

function setupPage(main) {
  const out = outcome(), name = text({ maxLength: 63 }), ssid = text({ maxLength: 32 }), password = secret({ maxLength: 64 }), apPassword = secret()
  const targets = el('fieldset'), broker = el('p', { class: 'soft' }), other = text({ placeholder: '/dev/ttyUSB0' })
  const chosen = () => [...targets.querySelectorAll('input:checked')].map(i => i.value)
  main.append(el('h1', {}, 'Set up a device'), el('div', { class: 'card' }, form(out, async () => {
    const picked = chosen(), port = other.value || picked.find(v => v.startsWith('port:'))?.slice(5)
    const aps = picked.filter(v => v.startsWith('ap:')).map(v => v.slice(3))
    if (port && aps.length || picked.filter(v => v.startsWith('port:')).length + (other.value ? 1 : 0) > 1) throw Error('Choose one serial port, or devices in setup mode.')
    await finished(await api('POST', 'setup', { port, targets: aps, name: name.value, ssid: ssid.value, password: password.value, ap_password: apPassword.value }))
    search()
    return 'Set up.'
  }, targets, field('Another serial port', other, 'The firmware needs CONFIG_PET_SERIAL=y'),
    field('WiFi network', ssid), field('WiFi password', password), field('Friendly name', name, 'Optional'),
    field('Password of the setup network', apPassword, 'Only if the firmware sets one'), broker,
    el('div', { class: 'buttons' }, el('button', { class: 'go' }, 'Set up'))), out,
  el('p', { class: 'soft' }, 'For a device in setup mode, this PC leaves its own WiFi for a moment and then returns to it.')))
  api('GET', 'defaults').then(d => {
    ssid.value = d.wifi.ssid
    if (d.wifi.password_set) password.placeholder = `empty: the saved password of ${d.wifi.ssid}`
    broker.replaceChildren(d.mqtt.host ? `The device will use the MQTT broker at ${d.mqtt.host}. ` : 'No MQTT broker is saved, so none is set on the device. ', el('a', { href: '#/defaults' }, 'Change'))
  }).catch(e => out.say(e.message, 'bad'))
  const ports = api('GET', 'ports').catch(() => [])
  whenFound(async ({ devices }) => {
    const before = chosen(), options = [
      ...devices.filter(d => d.setup_ap).map(d => [`ap:${d.id}`, `${d.id}, over WiFi`]),
      ...(await ports).map(p => [`port:${p.port}`, `${p.port}, ${p.name}`]),
    ]
    targets.replaceChildren(el('legend', {}, 'Device'), ...(options.length
      ? options.map(([value, label]) => check(label, { value, checked: before.includes(value) })[0])
      : [el('p', { class: 'soft' }, 'No serial port and no device in setup mode was found. Search again, or join the WiFi network named after the device with a phone.')]))
  })
}

function firmwarePage(main) {
  const image = imagePicker(), out = outcome(), url = text({ type: 'url' }), host = text()
  const go = (label, work, cls) => action(label, out, work, cls)
  main.append(el('h1', {}, 'Update a project'), card('Firmware', image.box, out),
    el('div', { class: 'columns' },
      card('Install now', el('p', { class: 'soft' }, 'On every device of the image’s project that is on this network. Each one confirms it or returns to its old firmware.'),
        el('div', { class: 'buttons' }, go('Install on all', async () => {
          const chosen = await image.read(), { project, version } = await api('POST', 'image', chosen)
          if (!(await ask(`Install ${project} ${version} on every ${project} device?`, 'Install on all'))) return
          await finished(await api('POST', 'ota', chosen))
          return 'Every device confirmed the new firmware.'
        }, 'go'))),
      card('Offer through Home Assistant', el('p', { class: 'soft' }, 'Announces the image over MQTT. Devices download it when told to.'),
        field('Image URL', url, 'Empty: this PC serves the image until you stop it or close espet gui'),
        field('Address of this PC', host, 'Only if devices cannot reach the one it picks'),
        el('div', { class: 'buttons' },
          go('Announce', async () => {
            await api('POST', 'release', { ...(await image.read()), url: url.value, host: host.value, port: 8070 }).then(refreshJobs)
          }, 'go'),
          go('Withdraw', async () => `Withdrew the ${(await api('POST', 'release/withdraw', await image.read())).project} release.`)))))
}

function defaultsPage(main) {
  const out = outcome(), box = el('div', { class: 'card' })
  main.append(el('h1', {}, 'WiFi and broker'), el('p', { class: 'soft' }, 'What new devices are set up with. The espet command uses the same values.'), box)
  show(box, async () => {
    const d = await api('GET', 'defaults')
    const kept = set => ({ placeholder: set ? 'saved, not shown' : 'not set' })
    const ssid = text({ value: d.wifi.ssid, maxLength: 32 }), pass = secret(kept(d.wifi.password_set))
    const host = text({ value: d.mqtt.host }), port = el('input', { type: 'number', min: 0, max: 65535, value: d.mqtt.port })
    const [tls, useTls] = check('Use TLS', { checked: d.mqtt.tls }), user = text({ value: d.mqtt.user }), mqttPass = secret(kept(d.mqtt.password_set))
    return [d.overridden.length > 0 && el('p', { class: 'notice warn' }, `Set in the environment, and used instead of what is saved: ${d.overridden.join(', ')}`),
      form(out, async () => {
        const r = await api('PUT', 'defaults', {
          wifi: { ssid: ssid.value, password: pass.value },
          mqtt: { host: host.value, port: Number(port.value), tls: useTls.checked, user: user.value, password: mqttPass.value },
        })
        pass.value = mqttPass.value = ''
        Object.assign(pass, kept(r.wifi.password_set))
        Object.assign(mqttPass, kept(r.mqtt.password_set))
        return `Saved to ${r.path}`
      }, field('WiFi network', ssid), field('WiFi password', pass, 'Forgotten if you change the network and leave this empty'),
        field('MQTT broker', host, 'Empty for none'), field('MQTT port', port, '0: 1883, or 8883 with TLS'), tls,
        field('MQTT user', user), field('MQTT password', mqttPass, 'Forgotten if you change the broker or user and leave this empty'),
        el('div', { class: 'buttons' }, el('button', { class: 'go' }, 'Save'))), out]
  })
}

// --------------------------------------------------------------------- jobs

const waiting = new Map()  // job: [resolve, reject, the page that shows its outcome]
// Jobs whose outcome was shown on their page, so that they need no card. Also after a reload.
let shown = new Set(JSON.parse(localStorage.getItem('shown') ?? '[]'))
const cards = new Map()  // job: its element
let polling = false

/** The result of a job that was just started. */
function finished({ job }) {
  return new Promise((resolve, reject) => { waiting.set(job, [resolve, reject, page]); refreshJobs() })
}

function drawJob(j) {
  const text = [...j.lines, ...(j.error ? [j.error.error] : [])].join('\n')
  const buttons = [
    j.state === 'running' && j.stoppable && el('button', { class: 'small', disabled: j.stopping, onclick: () => api('POST', `jobs/${j.id}/stop`, {}).then(refreshJobs, () => {}) }, 'Stop'),
    j.state !== 'running' && el('button', { class: 'small', onclick: () => api('DELETE', `jobs/${j.id}`, {}).then(refreshJobs, () => {}) }, 'Dismiss'),
  ]
  const log = text && el('pre', {}, text)
  const box = el('div', { class: `job ${j.state}` },
    el('div', { class: 'heading' }, el('strong', {}, j.title), el('span', { class: 'buttons' }, buttons)),
    j.state === 'running' && el('progress', j.progress === null ? {} : { value: j.progress }), log)
  return [box, log]
}

async function refreshJobs() {
  let jobs
  try { jobs = await api('GET', 'jobs') } catch (e) {
    for (const [, reject] of waiting.values()) reject(e)
    waiting.clear()
    return
  }
  for (const [id, [,, owner]] of waiting) {
    if (!owner.over && jobs.some(j => j.id === id && j.state !== 'running')) shown.add(id)
  }
  shown = new Set(jobs.map(j => j.id).filter(id => shown.has(id)))
  localStorage.setItem('shown', JSON.stringify([...shown]))
  const visible = jobs.filter(j => !shown.has(j.id))
  for (const j of visible) {
    const drawn = JSON.stringify(j)
    if (cards.get(j.id)?.drawn === drawn) continue
    const [box, log] = drawJob(j)
    const old = cards.get(j.id)
    old ? old.box.replaceWith(box) : $('jobs').append(box)
    if (log) log.scrollTop = log.scrollHeight
    cards.set(j.id, { box, drawn })
  }
  for (const [id, { box }] of cards) if (!visible.some(j => j.id === id)) { box.remove(); cards.delete(id) }
  for (const [id, [resolve, reject]] of [...waiting]) {
    const j = jobs.find(j => j.id === id)
    if (j?.state === 'running') continue
    waiting.delete(id)
    if (j?.state === 'done') api('GET', `jobs/${id}/result`).then(resolve, reject)
    else reject(new Failed(j?.error ?? { error: 'The job is gone.' }))
  }
  if (jobs.some(j => j.state === 'running') && !polling) {
    polling = true
    setTimeout(() => { polling = false; refreshJobs() }, 500)
  }
}

// -------------------------------------------------------------------- start

$('scan').onclick = search
$('open').onsubmit = e => { e.preventDefault(); location.hash = `#/device/${enc($('address').value.trim())}` }
addEventListener('hashchange', open)
open()
search()
refreshJobs()
