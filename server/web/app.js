/* Kodiak in a browser. It speaks the same protocol as the other clients
 * (doc/PROTOCOL.md) over a WebSocket. Whatever comes from other people is
 * only ever put on the page as text. */
'use strict';
(() => {
const T = { LOGIN: 1, USERS: 3, AVATAR: 5, CHAT: 0x10, PM: 0x11, ROOMS: 0x12, MKROOM: 0x13, JOIN: 0x14, LEAVE: 0x15, HISTORY: 0x17, MAIL: 0x18, TOPIC: 0x1a,
  LS: 0x20, GET: 0x21, PUT: 0x22, MKDIR: 0x23, FIND: 0x25, NEWS: 0x30, READ: 0x31, POST: 0x32, PING: 0x7f, ASSETS: 0x80, ASSET: 0x81, TYPING: 0x90,
  POLL: 0x91, VOTE: 0x92, ENDPOLL: 0x93, GETPOLL: 0x94, PICTURE: 0x95, BANNER: 0x96, AGREE: 0x97, INFO: 0x9b, EDIT: 0xa0, DELETE: 0xa1,
  DRAW: 0xa6, DRAWN: 0xa7, WIPE: 0xa8, GAME: 0xa9, REGISTER: 6, MEMBERS: 0x19, KICK: 0x40, ANNOUNCE: 0x41, BAN: 0x42, BANS: 0x43, UNBAN: 0x44, LOG: 0x45,
  ACCTS: 0x70, SETACCT: 0x71, DELACCT: 0x72, CONFIG: 0x98, SETCONFIG: 0x99, ROOMSET: 0xa3, MEMBER: 0xb0, INVITE: 0xb1, INVITES: 0xb2, UNINVITE: 0xb3, GUESS: 0xb6, OK: 0x8000, ERROR: 0xffff };
const F = { TEXT: 1, LOGIN: 2, PASSWORD: 3, NICK: 4, ICON: 5, USER_ID: 6, PERMS: 7, SERVER: 8, MOTD: 9, USER: 10, PATH: 11, OFFSET: 12, SIZE: 13, TOKEN: 14,
  ENTRY: 15, NEWS_ID: 16, PARENT: 17, SUBJECT: 18, BODY: 19, POST: 20, EMOTE: 21, CODE: 22, VERSION: 23, TIME: 24, AUTHOR: 25, ROOM_ID: 26, ROOM: 27,
  NAME: 28, COUNT: 30, AVATAR: 34, LINE: 37, KIND: 39, DATA: 40, ASSET: 41, FLAGS: 42, OPTION: 43, STATUS: 45, MSG_ID: 46, REPLY_TO: 47, QUOTE: 48, SEALED: 52, STROKE: 53, PORT: 29, ACCOUNT: 33, BAN: 38, SETTING: 44, INVITE: 56 };
const P = { PM: 2, UPLOAD: 8, MKDIR: 16, POST: 128, KICK: 512, ANNOUNCE: 1024, ROOMS: 2048, ACCOUNTS: 4096 };
const $ = id => document.getElementById(id);
const enc = new TextEncoder(), dec = new TextDecoder();

/* ---------------------------------------------------------- the protocol */

class Msg {
  constructor(type, txn, bytes) {
    this.type = type; this.txn = txn; this.f = [];
    const v = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
    for (let i = 0; i + 6 <= bytes.length;) {
      const id = v.getUint16(i), n = v.getUint32(i + 2);
      if (i + 6 + n > bytes.length) break;
      this.f.push([id, bytes.subarray(i + 6, i + 6 + n)]);
      i += 6 + n;
    }
  }
  raw(id) { const x = this.f.find(x => x[0] === id); return x && x[1]; }
  all(id) { return this.f.filter(x => x[0] === id).map(x => x[1]); }
  str(id) { const d = this.raw(id); return d ? dec.decode(d) : ''; }
  num(id) { const d = this.raw(id); return d ? num(d) : 0; }
  big(id) { const d = this.raw(id); return d && d.length === 8 ? hex(d) : ''; }       // a message number: only ever compared and sent back
}
const num = d => d.reduce((a, b) => a * 256 + b, 0);
const hex = d => Array.from(d, b => b.toString(16).padStart(2, '0')).join('');
const unhex = s => Uint8Array.from(s.match(/../g), x => parseInt(x, 16));
const u8 = n => Uint8Array.of(n), u16 = n => Uint8Array.of(n >> 8, n), u32 = n => Uint8Array.of(n >>> 24, n >>> 16, n >>> 8, n);
const u64 = n => { const b = new Uint8Array(8); new DataView(b.buffer).setBigUint64(0, BigInt(n)); return b; };

let ws = null, txn = 0, waiting = new Map(), inbox = new Uint8Array(0);
let me = 0, perms = 0, nick = '', users = new Map(), assets = new Map(), last = null, retry = 0, away = 0;

function frame(type, id, fields) {
  const parts = fields.map(([k, d]) => [k, typeof d === 'string' ? enc.encode(d) : d]);
  const len = 6 + parts.reduce((a, [, d]) => a + 6 + d.length, 0), out = new Uint8Array(4 + len), v = new DataView(out.buffer);
  v.setUint32(0, len); v.setUint16(4, type); v.setUint32(6, id);
  let i = 10;
  for (const [k, d] of parts) { v.setUint16(i, k); v.setUint32(i + 2, d.length); out.set(d, i + 6); i += 6 + d.length; }
  return out;
}
/* Ask the server something; the answer, or an Error with its reason. */
function ask(type, ...fields) {
  return new Promise((yes, no) => {
    if (!ws || ws.readyState !== 1) return no(new Error('Not connected.'));
    const id = ++txn;
    waiting.set(id, [yes, no]);
    ws.send(frame(type, id, fields));
  });
}
const tell = (type, ...fields) => { if (ws && ws.readyState === 1) ws.send(frame(type, 0, fields)); };
/* ask(), with a refusal shown to the person. */
const attempt = (...a) => ask(...a).catch(e => { note(cur, e.message, 'shout'); return null; });

function received(bytes) {
  const all = new Uint8Array(inbox.length + bytes.length);
  all.set(inbox); all.set(bytes, inbox.length);
  let i = 0;
  while (all.length - i >= 10) {
    const v = new DataView(all.buffer, i), n = v.getUint32(0);
    if (all.length - i < 4 + n) break;
    queue.push(new Msg(v.getUint16(4), v.getUint32(6), all.slice(i + 10, i + 4 + n)));
    i += 4 + n;
  }
  inbox = all.slice(i);
  if (!busy) handle();
}
/* One at a time, and after an answer whoever asked goes first: what the
 * server says next (who runs the room just joined, say) builds on it. */
const queue = [], next = new MessageChannel();
const turn = () => new Promise(go => { next.port1.onmessage = go; next.port2.postMessage(0); });
let busy = false;
async function handle() {
  busy = true;
  for (let m; (m = queue.shift());) {
    const w = m.txn && waiting.get(m.txn);
    if (w) {
      waiting.delete(m.txn);
      if (m.type === T.ERROR) w[1](Object.assign(new Error(m.str(F.TEXT) || 'The server refused.'), { code: m.num(F.CODE) })); else w[0](m);
      await turn();
    } else if (!m.txn) {
      try { event(m); } catch (e) { console.error(e); }
    }
  }
  busy = false;
}

/* ---------------------------------------------------------- small things for the page */

function el(tag, props, ...kids) {
  const e = document.createElement(tag);
  for (const k in props || {}) k in e ? e[k] = props[k] : e.setAttribute(k, props[k]);
  e.append(...kids.filter(k => k !== null && k !== undefined));
  return e;
}
const clock = t => new Date(t * 1000).toLocaleTimeString([], { hour: '2-digit', minute: '2-digit' });
const size = n => { const u = ['bytes', 'KB', 'MB', 'GB', 'TB']; let i = 0; while (n >= 1024 && i < 4) { n /= 1024; i++; } return (i && n < 10 ? n.toFixed(1) : Math.round(n)) + ' ' + u[i]; };
const store = (k, v) => { try { if (v === undefined) return localStorage.getItem(k) || ''; localStorage.setItem(k, v); } catch { /* private browsing */ } return ''; };

/* A question with fields and buttons. Gives the fields' values, or null. */
function dialog(title, parts, buttons) {
  const d = $('dlg'), form = d.firstElementChild, [bar, inside, row] = form.children, inputs = [];
  if (d.open) d.close('');
  bar.textContent = title;
  inside.replaceChildren(...parts.map(p => {
    if (typeof p === 'string') return el('p', {}, p);
    if (p instanceof Node) return p;
    const i = p.choose ? el('select', {}, ...p.choose.map(o => el('option', { value: o, textContent: o, selected: o === p.value }))) : el(p.lines ? 'textarea' : 'input', { value: p.value || '', maxLength: p.max || 4000 });
    if (p.type) i.type = p.type;
    inputs.push(i);
    if (p.type === 'checkbox') { i.checked = !!p.on; return el('label', { className: 'tick' }, i, p.label); }
    return el('label', {}, p.label, i);
  }));
  row.replaceChildren(...(buttons || ['Cancel', 'OK']).map((b, i, all) => el('button', { value: i === 0 && all.length > 1 ? '' : b, textContent: b, className: i === all.length - 1 ? 'main' : '', type: 'submit' })));
  return new Promise(done => {
    form.onsubmit = null;
    form.onkeydown = e => { if (e.key === 'Enter' && e.target.tagName === 'INPUT') { e.preventDefault(); row.lastElementChild.click(); } };
    // the event for closing an earlier question can arrive when this one is already up
    d.onclose = () => d.open || done(d.returnValue ? { button: d.returnValue, v: inputs.map(i => i.type === 'checkbox' ? i.checked : i.value) } : null);
    d.returnValue = '';
    d.showModal();
    if (inputs[0]) inputs[0].focus();
  });
}

/* Pixels to something an <img> can show. */
function picture(w, h, d, step) {
  const c = el('canvas', { width: w, height: h }), x = c.getContext('2d'), im = x.createImageData(w, h);
  for (let i = 0, o = 0; o < im.data.length; i += step, o += 4) {
    im.data[o] = d[i]; im.data[o + 1] = d[i + 1]; im.data[o + 2] = d[i + 2]; im.data[o + 3] = step === 4 ? d[i + 3] : 255;
  }
  x.putImageData(im, 0, 0);
  return c.toDataURL();
}

/* Text with links and the server's emoji in it. */
function rich(text) {
  const out = [], find = /(https?:\/\/[^\s<>"\\`]+)|:([a-z0-9_]{1,24}):/g;
  let at = 0;
  for (let m; (m = find.exec(text));) {
    let node = null, len = m[0].length;
    if (m[1]) {
      const url = m[1].replace(/[.,;:!?)']+$/, '');
      len = url.length;
      find.lastIndex = m.index + len;
      node = el('a', { href: url, target: '_blank', rel: 'noopener noreferrer' }, url);
    } else {
      const a = assets.get('1:' + m[2]);
      if (a && a.url) node = el('img', { src: a.url, alt: m[0], title: m[0], className: 'e' });
      else find.lastIndex = m.index + m[0].length - 1;             // its last colon may begin another
    }
    if (!node) continue;
    out.push(text.slice(at, m.index), node);
    at = m.index + len;
  }
  out.push(text.slice(at));
  return out;
}

/* ---------------------------------------------------------- conversations */

const convs = new Map();
let cur = null, page = 'chat', answering = null;

function conv(key, title) {
  let c = convs.get(key);
  if (!c) convs.set(key, c = { key, title, items: [], unread: 0, topic: '', members: null, owner: 0, slow: 0, poll: null, typing: '', typingUntil: 0, draft: '', drawn: false });
  return c;
}
const roomOf = c => c.key.startsWith('room:') ? +c.key.slice(5) : 0, isPm = c => c.key.startsWith('pm:'), personOf = c => isPm(c) ? c.uid : 0;
/* The conversation with one person: known by their account where they have
 * one, so that it goes on when they leave and come back. */
const pmOf = uid => [...convs.values()].find(c => isPm(c) && uid && c.uid === uid);
function pm(uid, login, title) {
  let c = pmOf(uid) || (login && convs.get('pm:@' + login));
  if (!c) { c = conv(login ? 'pm:@' + login : 'pm:' + uid, title); c.login = login || ''; c.uid = uid; }
  if (login && !c.login) c.login = login;
  if (uid) c.uid = uid;
  return c;
}
/* Is someone we were writing to here (again)? */
const lookAgain = () => [...convs.values()].filter(c => isPm(c) && c.login && !c.uid).forEach(c => ask(T.MEMBER, [F.LOGIN, c.login]).then(m => {
  c.uid = m.num(F.USER_ID);
  if (c.uid && c.away) { c.away = false; note(c, `${m.str(F.NICK)} is here.`); c.title = m.str(F.NICK); badges(); }
}).catch(() => {}));

/* What was the last thing here when we left, by the room's name; and which rooms may call. */
const saved = k => { try { return JSON.parse(store(k)) || {}; } catch { return {}; } };
const seen = saved('kodiak-seen'), rules = saved('kodiak-notify'), RULE = ['Everything', 'My name', 'Nothing'];
function saw(c, id) {
  if (!id || isPm(c) || (seen[c.key === 'main' ? '' : c.title] || '') >= id) return;
  seen[c.key === 'main' ? '' : c.title] = id;
  store('kodiak-seen', JSON.stringify(seen));
}
const rule = c => isPm(c) ? 0 : rules[c.key === 'main' ? '' : c.title] || 0;
const named = it => !!nick && ((it.text || '').toLowerCase().includes(nick.toLowerCase()) || (it.quote || '').startsWith(nick + ':'));
const calls = (c, it) => rule(c) === 0 || (rule(c) === 1 && named(it));
const mayMod = c => !!(perms & P.KICK || (roomOf(c) && c.owner === me));
const place = m => { const r = m.num(F.ROOM_ID); return r ? convs.get('room:' + r) : convs.get('main'); };
const where = c => roomOf(c) ? [[F.ROOM_ID, u32(roomOf(c))]] : [];

function push(c, it) {
  if (!c) return;
  saw(c, it.id);
  it.when = it.when || Date.now() / 1000;
  c.items.push(it);
  if (c.items.length > 800) c.items.splice(0, 200);
  const shown = c === cur && page === 'chat';
  if (shown) {
    const log = $('log'), end = log.scrollHeight - log.scrollTop - log.clientHeight < 60;
    log.append(draw(it));
    if (end || it.mine) log.scrollTop = log.scrollHeight;
  }
  if ((!shown || document.hidden) && it.nick && !it.mine && !it.old && calls(c, it)) { c.unread++; badges(); }
}
const note = (c, text, kind) => push(c || convs.get('main'), { note: kind || 'note', text });

function draw(it) {
  if (it.fresh) return el('div', { className: 'fresh' }, 'New since you were last here');
  const time = el('time', {}, clock(it.when));
  if (it.note) return el('div', { className: 'msg ' + it.note }, time, ...rich(it.text));
  const who = el('b', {}, it.emote ? `* ${it.nick} ` : `${it.nick}: `);
  const e = el('div', { className: 'msg' + (it.mine ? ' mine' : '') + (it.emote ? ' emote' : '') },
    it.quote ? el('q', {}, it.quote) : null, time, who,
    ...(it.pic ? [el('img', { src: it.pic, className: 'p', alt: 'Picture from ' + it.nick })] : rich(it.text)),
    it.edited ? el('small', {}, ' (edited)') : null);
  if (it.id) {
    e.tabIndex = 0;
    const open = ev => {
      if (ev.target.closest('a, button') || String(getSelection())) return;
      const had = e.nextElementSibling && e.nextElementSibling.className === 'acts';
      document.querySelectorAll('.acts').forEach(x => x.remove());
      if (had) return;
      const room = roomOf(cur), mod = mayMod(cur), acts = [el('button', { type: 'button', onclick: () => reply(it) }, 'Reply')];
      if (it.mine) acts.push(el('button', { type: 'button', onclick: () => edit(it) }, 'Edit'));
      if (it.mine || mod) acts.push(el('button', { type: 'button', onclick: () => attempt(T.DELETE, [F.ROOM_ID, u32(room)], [F.MSG_ID, unhex(it.id)]) }, 'Delete'));
      e.after(el('div', { className: 'acts' }, ...acts));
    };
    e.onclick = open;
    e.onkeydown = ev => { if (ev.key === 'Enter' && ev.target === e) open(ev); };
  }
  return e;
}

function reply(it) {
  answering = it;
  $('reply').hidden = !it;
  if (it) $('reply').firstElementChild.textContent = `Answering ${it.nick}: ${it.text}`;
  document.querySelectorAll('.acts').forEach(x => x.remove());
  $('line').focus();
}
async function edit(it) {
  const c = cur, r = await dialog('Edit', [{ label: 'Change it to', value: it.text, max: 2000 }], ['Cancel', 'Change']);
  if (r && r.v[0].trim()) attempt(T.EDIT, [F.ROOM_ID, u32(roomOf(c))], [F.MSG_ID, unhex(it.id)], [F.TEXT, r.v[0]]);
}

function redraw() {
  const log = $('log');
  log.replaceChildren(...cur.items.map(draw));
  log.scrollTop = log.scrollHeight;
}

function badges() {
  const list = [...convs.values()].sort((a, b) => (b.key === 'main') - (a.key === 'main'));       // what waited for us can come before the main chat is there
  $('convs').replaceChildren(...list.map(c => el('button', { className: 'place', onclick: () => open(c), 'aria-current': c === cur && page === 'chat' ? 'page' : 'false' },
    el('span', {}, c.title), c.unread ? el('b', {}, String(c.unread)) : null)),
    el('button', { className: 'place', onclick: rooms }, el('span', {}, 'Rooms…')));
  document.querySelectorAll('[data-page]').forEach(b => b.setAttribute('aria-current', b.dataset.page === page ? 'page' : 'false'));
  const n = list.reduce((a, c) => a + c.unread, 0);
  document.title = (n ? `(${n}) ` : '') + ($('s-name').textContent || 'Kodiak');
}

function open(c) {
  if (cur && cur !== c) cur.draft = $('line').value;
  const other = cur !== c;
  cur = c;
  c.unread = 0;
  show('chat');
  if (other) { $('line').value = c.draft; reply(null); }
  redraw();
  heading();
  people();
  if (matchMedia('(min-width: 601px)').matches) $('line').focus();
}

function show(p) {
  page = p;
  for (const s of document.querySelectorAll('.page')) s.hidden = s.id !== 'p-' + p;
  $('app').classList.add('in');
  $('emoji').hidden = true;
  heading();
  badges();
}

function heading() {
  const tools = $('tools');
  $('title').textContent = page === 'chat' ? cur.title : { files: 'Files', news: 'News', people: 'People', admin: 'Administer' }[page];
  tools.replaceChildren();
  $('topic').hidden = $('poll').hidden = true;
  if (page !== 'chat') return;
  const room = roomOf(cur);
  if (room) {
    tools.append(el('button', { onclick: board }, 'Draw'), el('button', { onclick: () => leave(cur) }, 'Leave'));
    const run = users.get(cur.owner), extra = [cur.topic, run ? `${run.nick} runs this room` : '', cur.slow ? `one line every ${cur.slow} seconds` : ''].filter(Boolean);
    $('topic').textContent = extra.join(' · ');
    $('topic').hidden = !extra.length;
  }
  if (isPm(cur)) {
    tools.append(el('button', { onclick: () => { convs.delete(cur.key); open(convs.get('main')); } }, 'Close'));
    $('topic').textContent = 'Not end-to-end encrypted: whoever runs this server could read this conversation.';
    $('topic').hidden = false;
  } else tools.append(el('button', { onclick: more }, 'More…'));
  poll();
  typing();
}
/* The less frequent things about a place. */
function more() {
  const c = cur, k = c.key === 'main' ? '' : c.title;
  const choice = (text, small, then) => el('button', { type: 'button', className: 'item', onclick: () => { $('dlg').close(''); then(); } }, el('span', {}, text), el('small', {}, small));
  dialog(c.title, [el('div', { className: 'list' }, choice('Ask everyone something', 'a poll', newPoll),
    ...RULE.map((r, i) => choice(`Notify me: ${r.toLowerCase()}`, rule(c) === i ? 'now' : '', () => { rules[k] = i; store('kodiak-notify', JSON.stringify(rules)); })),
    roomOf(c) && mayMod(c) ? choice(c.keep ? 'Close this room when it is empty' : 'Keep this room when it is empty', c.keep ? 'it stays now' : '', () => attempt(T.ROOMSET, [F.ROOM_ID, u32(roomOf(c))], [F.FLAGS, u32(c.keep ? 0 : 1)])) : '')], ['Close']);
}
function typing() { $('typing').textContent = cur && Date.now() < cur.typingUntil ? `${cur.typing} is typing…` : ''; }

/* ---------------------------------------------------------- polls */

function gotPoll(c, m) {
  if (!c || !m.raw(F.TEXT)) return;
  const was = c.poll && c.poll.q === m.str(F.TEXT) ? c.poll.mine : -1;
  c.poll = { q: m.str(F.TEXT), by: m.str(F.NICK), uid: m.num(F.USER_ID), closed: m.num(F.FLAGS) & 1, mine: m.raw(F.COUNT) ? m.num(F.COUNT) : was,
    o: m.all(F.OPTION).map(d => ({ n: num(d.subarray(0, 4)), t: dec.decode(d.subarray(4)) })) };
  if (c === cur) poll();
}
function poll() {
  const p = cur.poll, box = $('poll');
  box.hidden = !p;
  if (!p) return;
  box.replaceChildren(el('strong', {}, p.q), el('small', {}, ` asked by ${p.by}${p.closed ? ' (ended)' : ''}`), el('br'),
    ...p.o.map((o, i) => el('button', { disabled: !!p.closed, 'aria-pressed': p.mine === i ? 'true' : 'false', onclick: async () => {
      if (await attempt(T.VOTE, [F.ROOM_ID, u32(roomOf(cur))], [F.COUNT, u32(i)])) { p.mine = i; if (cur.poll) cur.poll.mine = i; poll(); }
    } }, `${o.t} (${o.n})`)),
    p.closed ? el('button', { onclick: () => { cur.poll = null; poll(); } }, 'Hide') : p.uid === me || perms & P.KICK ? el('button', { onclick: () => attempt(T.ENDPOLL, [F.ROOM_ID, u32(roomOf(cur))]) }, 'End it') : null);
}
async function newPoll() {
  const c = cur, r = await dialog('Poll', [{ label: 'Question', max: 200 }, { label: 'Choices, one to a line (2 to 8)', lines: true }], ['Cancel', 'Ask']);
  const o = r ? r.v[1].split('\n').map(s => s.trim()).filter(Boolean) : [];
  if (r) attempt(T.POLL, [F.ROOM_ID, u32(roomOf(c))], [F.TEXT, r.v[0]], ...o.map(s => [F.NAME, s]));
}

/* ---------------------------------------------------------- people */

function people() {
  const ids = cur && cur.members ? cur.members : [...users.keys()];
  const list = ids.map(id => users.get(id)).filter(Boolean).map(u => el('button', { className: 'person' + (u.perms & P.KICK ? ' admin' : u.perms & P.PM ? '' : ' guest') + (u.id === me ? ' self' : ''), onclick: () => person(u) },
    u.pic ? el('img', { src: u.pic, alt: '' }) : el('i'), el('span', {}, u.nick), u.away ? el('small', {}, 'away') : cur && cur.members && u.id === cur.owner ? el('small', {}, 'runs it') : null));
  const bar = t => el('h2', { className: 'bar' }, t);
  if (perms & P.PM) list.push(el('button', { className: 'person', onclick: members }, el('span', {}, 'Members…')));
  $('people').replaceChildren(bar(cur && cur.members ? 'In this room' : `${users.size} online`), ...list);
  $('p-people').replaceChildren(...list.map(b => { const c = b.cloneNode(true); c.onclick = b.onclick; return c; }));
}

/* Everyone with an account, here or not: whoever is away gets it later. */
async function members() {
  const m = await attempt(T.MEMBERS);
  if (!m) return;
  const list = el('div', { className: 'list' }, ...m.all(F.ACCOUNT).map(d => {
    const name = dec.decode(d.subarray(4)), on = num(d.subarray(0, 4)) & 1;
    return el('button', { type: 'button', className: 'item', onclick: async () => {
      $('dlg').close('');
      const k = await attempt(T.MEMBER, [F.LOGIN, name]);
      if (!k) return;
      const uid = k.num(F.USER_ID);
      if (uid === me) return;
      open(pm(uid, name, k.str(F.NICK) || name));
    } }, el('span', {}, name), el('small', {}, on ? 'online' : 'away'));
  }));
  dialog('Members', [list], ['Close']);
}

async function person(u) {
  const m = await attempt(T.INFO, [F.USER_ID, u32(u.id)]);
  if (!m) return;
  const idle = Math.floor(m.num(F.COUNT) / 60);
  const r = await dialog(m.str(F.NICK), [m.str(F.TEXT) || '(has not written anything about themselves)',
    `${m.num(F.KIND) ? 'Has an account here' : 'Guest'}. Connected since ${clock(m.num(F.TIME))}${idle > 1 ? `, last wrote ${idle} minutes ago` : ''}.`], u.id === me ? ['Close'] : ['Close', ...(perms & P.KICK ? ['Disconnect…'] : []), ...(perms & P.PM ? ['Message'] : [])]);
  if (r && r.button === 'Message') open(pm(u.id, m.str(F.AUTHOR), u.nick));
  if (r && r.button === 'Disconnect…') {
    const k = await dialog('Disconnect ' + u.nick, [{ label: 'Also ban their address and account', type: 'checkbox' }, { label: 'Reason (for your own records)', max: 200 }], ['Cancel', 'Disconnect']);
    if (k && k.v[0]) attempt(T.BAN, [F.USER_ID, u32(u.id)], [F.TEXT, k.v[1]]); else if (k) attempt(T.KICK, [F.USER_ID, u32(u.id)]);
  }
}

function parseUser(d) {
  const old = users.get(num(d.subarray(0, 4)));
  const u = { id: num(d.subarray(0, 4)), icon: num(d.subarray(4, 6)), perms: num(d.subarray(6, 10)), nick: dec.decode(d.subarray(10)), away: old ? old.away : 0, pic: '' };
  users.set(u.id, u);
  if (u.icon === 0xffff) ask(T.AVATAR, [F.USER_ID, u32(u.id)]).then(m => { const a = m.raw(F.AVATAR); if (a && a.length === 4096) { u.pic = picture(32, 32, a, 4); people(); } }).catch(() => {});
  return u;
}

/* ---------------------------------------------------------- rooms */

async function rooms() {
  const m = await attempt(T.ROOMS);
  if (!m) return;
  const list = el('div', { className: 'list' }, ...m.all(F.ROOM).map(d => {
    const id = num(d.subarray(0, 4)), n = num(d.subarray(4, 8)), name = dec.decode(d.subarray(8)), locked = n >= 0x80000000;
    return el('button', { type: 'button', className: 'item', onclick: () => { $('dlg').close(''); join(id, name, locked); } }, el('span', {}, name), el('small', {}, `${n % 0x80000000} here${locked ? ', needs a password' : ''}`));
  }));
  if (!list.children.length) list.append(el('p', { className: 'empty' }, 'No rooms are open.'));
  const r = await dialog('Rooms', [list], perms & P.ROOMS ? ['Close', 'New room…'] : ['Close']);
  if (!r || r.button === 'Close') return;
  const n = await dialog('New room', [{ label: 'Name', max: 40 }, { label: 'Password (leave empty to let everyone in)', max: 60 }], ['Cancel', 'Make it']);
  if (!n) return;
  const made = await attempt(T.MKROOM, [F.NAME, n.v[0]], ...(n.v[1] ? [[F.PASSWORD, n.v[1]]] : []));
  if (made) enter(made.num(F.ROOM_ID), n.v[1]);
}
async function join(id, name, locked) {
  if (convs.has('room:' + id)) return open(convs.get('room:' + id));
  const r = locked ? await dialog(name, [{ label: 'Password', type: 'password' }], ['Cancel', 'Join']) : { v: [''] };
  if (r) enter(id, r.v[0]);
}
async function enter(id, password, quiet) {
  const m = await (quiet ? ask(T.JOIN, [F.ROOM_ID, u32(id)], [F.PASSWORD, password]).catch(() => null) : attempt(T.JOIN, [F.ROOM_ID, u32(id)], ...(password ? [[F.PASSWORD, password]] : [])));
  if (!m) return;
  const c = conv('room:' + id, m.str(F.NAME));
  c.topic = m.str(F.TEXT);
  c.password = password;
  c.members = m.all(F.USER_ID).map(num);
  if (!quiet) open(c); else badges();
  await history(c);
  if (m.str(F.SUBJECT)) note(c, `Music is playing here: ${m.str(F.SUBJECT)}. It cannot be heard in a browser.`);
  if (m.num(F.COUNT)) note(c, 'There is something on the whiteboard. Press Draw to see it.');
}
function leave(c) {
  attempt(T.LEAVE, [F.ROOM_ID, u32(roomOf(c))]);
  convs.delete(c.key);
  open(convs.get('main'));
}
async function history(c) {
  const room = roomOf(c);
  const m = await ask(T.HISTORY, [F.ROOM_ID, u32(room)]).catch(() => null);
  let it = null;
  const old = [];
  for (const [id, d] of m ? m.f : []) {
    if (id === F.LINE && d.length >= 11) {
      const n = num(d.subarray(9, 11));
      old.push(it = { old: true, when: num(d.subarray(0, 8)), emote: d[8] === 1, nick: dec.decode(d.subarray(11, 11 + n)), text: dec.decode(d.subarray(11 + n)) });
    } else if (!it) continue;
    else if (id === F.MSG_ID) it.id = hex(d);
    else if (id === F.FLAGS) { it.mine = !!(num(d) & 1); it.edited = !!(num(d) & 2); }
    else if (id === F.QUOTE) it.quote = dec.decode(d);
    else if (id === F.REPLY_TO) it.to = hex(d);
  }
  const before = seen[c.key === 'main' ? '' : c.title], first = before ? old.findIndex(o => o.id > before && !o.mine) : -1;
  if (old.length) saw(c, old[old.length - 1].id);
  if (first >= 0) old.splice(first, 0, { fresh: true });
  c.items = old.concat(c.items.filter(i => !i.id || !old.some(o => o.id === i.id)));
  if (c === cur && page === 'chat') redraw();
  ask(T.GETPOLL, [F.ROOM_ID, u32(room)]).then(p => gotPoll(c, p)).catch(() => {});
}

/* ---------------------------------------------------------- things that happen */

function event(m) {
  const uid = m.num(F.USER_ID), who = users.get(uid), name = who ? who.nick : 'Someone', c = m.raw(F.ROOM_ID) ? place(m) : null;
  switch (m.type) {
  case 0x101: {                                                 // chat
    const to = place(m), text = m.str(F.TEXT);
    if (to) to.typingUntil = 0;
    push(to, { id: m.big(F.MSG_ID), nick: m.str(F.NICK), text, emote: m.num(F.EMOTE) === 1, mine: uid === me, when: m.num(F.TIME), quote: m.str(F.QUOTE), to: m.big(F.REPLY_TO) });
    if (to && rule(to) === 2) { /* nothing here calls */ } else if (m.str(F.NAME)) play(m.str(F.NAME));
    else if (uid !== me && named({ text, quote: m.str(F.QUOTE) })) play('mention');
    typing();
    break;
  }
  case 0x102: {                                                 // a private message
    const p = pm(uid, m.str(F.AUTHOR), m.str(F.NICK));
    p.typingUntil = 0;
    if (m.num(F.FLAGS) & 1 && !p.late) { p.late = true; note(p, `Kept for you since ${new Date(m.num(F.TIME) * 1000).toLocaleString()}:`); }
    push(p, { nick: m.str(F.NICK), text: m.raw(F.SEALED) ? '(' + (m.num(F.KIND) ? 'sent you a file, which only the Kodiak program can fetch' : 'encrypted, and this browser has no key for it') + ')' : m.str(F.TEXT), when: m.num(F.TIME) });
    play('message');
    badges();
    break;
  }
  case 0x103: case 0x105: {
    const d = m.raw(F.USER);
    if (!d) break;
    const old = users.get(num(d.subarray(0, 4))), u = parseUser(d);
    u.away = m.num(F.FLAGS) & 1;
    if (!old) { note(convs.get('main'), `${u.nick} joined`); play('join'); lookAgain(); }
    else if (old.nick !== u.nick) {
      note(convs.get('main'), `${old.nick} is now known as ${u.nick}`);
      if (pmOf(u.id)) { pmOf(u.id).title = u.nick; badges(); }
    }
    if (u.id === me) nick = u.nick;
    people();
    break;
  }
  case 0x104:
    note(convs.get('main'), `${name} left`);
    { const p = pmOf(uid); if (p) {
      p.uid = 0;
      if (!p.login) note(p, `${name} left`);
      else ask(T.MEMBER, [F.LOGIN, p.login]).then(k => {        // they may be here from somewhere else as well
        p.uid = k.num(F.USER_ID);
        if (!p.uid && !p.away) { p.away = true; note(p, `${name} left. What you write now waits for them.`); }
      }).catch(() => {});
    } }
    users.delete(uid);
    people();
    break;
  case 0x106: play('news'); if (page === 'news') news(); else note(convs.get('main'), 'There is something new on the news board.'); break;
  case 0x107: note(convs.get('main'), 'Server announcement: ' + m.str(F.TEXT), 'shout'); play('announce'); break;
  case 0x108: last = null; bye(m.str(F.TEXT) || 'You were disconnected.'); break;
  case 0x109: if (page === 'news') news(); break;
  case 0x10a: case 0x10b:
    if (!c) break;
    c.members = c.members.filter(i => i !== uid).concat(m.type === 0x10a ? [uid] : []);
    note(c, `${name} ${m.type === 0x10a ? 'joined' : 'left'} the room`);
    people();
    break;
  case 0x10f: note(convs.get('main'), `${m.str(F.AUTHOR)} left you a message: ${m.str(F.TEXT)}`, 'shout'); play('message'); break;
  case 0x110: if (c) { c.topic = m.str(F.TEXT); note(c, c.topic ? `${m.str(F.NICK)} set the topic: ${c.topic}` : `${m.str(F.NICK)} cleared the topic`); heading(); } break;
  case 0x111: asset(m.num(F.KIND), m.str(F.NAME), m.num(F.COUNT)); break;
  case 0x113: if (c) note(c, m.str(F.TEXT) ? `${name} is playing: ${m.str(F.TEXT)} (not heard in a browser)` : 'The music stopped.'); break;
  case 0x114: {
    const t = m.num(F.FLAGS) & 1 ? pmOf(uid) : place(m);
    if (t && uid !== me) { t.typing = name; t.typingUntil = Date.now() + 4000; typing(); }
    break;
  }
  case 0x115: gotPoll(place(m), m); break;
  case 0x116: {
    const d = m.raw(F.DATA), t = m.num(F.FLAGS) & 1 ? pm(uid, '', m.str(F.NICK)) : place(m);
    const w = d ? num(d.subarray(0, 2)) : 0, h = d ? num(d.subarray(2, 4)) : 0;
    if (w > 0 && h > 0 && w <= 240 && h <= 240 && d.length === 4 + w * h * 3) push(t, { nick: m.str(F.NICK), text: '[picture]', pic: picture(w, h, d.subarray(4), 3), mine: uid === me, when: m.num(F.TIME) });
    badges();
    break;
  }
  case 0x117: case 0x118: {                                     // changed, deleted
    const t = place(m), id = m.big(F.MSG_ID);
    if (!t || !id) break;
    if (m.type === 0x117) t.items.filter(i => i.id === id).forEach(i => { i.text = m.str(F.TEXT); i.edited = true; });
    else {
      t.items = t.items.filter(i => i.id !== id);
      t.items.filter(i => i.to === id).forEach(i => { i.quote = ''; });
    }
    if (t === cur && page === 'chat') redraw();
    break;
  }
  case 0x119: perms = m.num(F.PERMS); $('b-admin').hidden = !(perms & (P.KICK | P.ACCOUNTS)); note(convs.get('main'), 'An administrator changed what you are allowed to do here.'); break;
  case 0x11a:
    if (!c) break;
    c.owner = uid; c.slow = m.num(F.COUNT); if (c.items.length && !!c.keep !== !!(m.num(F.FLAGS) & 1)) note(c, m.num(F.FLAGS) & 1 ? 'This room stays, also when everyone has left.' : 'This room closes when the last one leaves.');
    c.keep = m.num(F.FLAGS) & 1;
    if (c === cur) { heading(); people(); }
    break;
  case 0x11b: if (c) { if (c === cur && $('board').open) stroke(m.raw(F.STROKE)); else if (!c.drawn) { c.drawn = true; note(c, `${name} is drawing on the whiteboard. Press Draw to see it.`); } } break;
  case 0x11c: if (c) { if (c === cur) blank(); if (!m.num(F.FLAGS)) note(c, `${name} wiped the whiteboard.`); } break;
  case 0x120: if (c) guess(c, uid, m); break;
  case 0x11d: if (/ invite /.test(m.str(F.TEXT))) { note(pm(uid, '', m.str(F.NICK)), `${m.str(F.NICK)} invites you to a game, which needs the Kodiak program.`); badges(); } break;
  case 0x11e: if (c) { convs.delete(c.key); if (c === cur) open(convs.get('main')); note(convs.get('main'), `${c.title}: ${m.str(F.TEXT)}`, 'shout'); badges(); } break;
  case 0x11f: note(m.num(F.ROOM_ID) ? c : convs.get('main'), m.str(F.TEXT)); break;
  }
}

/* ---------------------------------------------------------- emoji and sounds */

let audio = null, noisy = store('kodiak-sounds') === 'on';
async function asset(kind, name, there) {
  const key = kind + ':' + name;
  if (!there) { assets.delete(key); return; }
  const a = { kind, name };
  assets.set(key, a);
  if (kind === 2) return;                                       // a sound is fetched when it is first needed
  const m = await ask(T.ASSET, [F.KIND, u8(kind)], [F.NAME, name]).catch(() => null), d = m && m.raw(F.DATA);
  if (d && d.length === 4096) a.url = picture(32, 32, d, 4);
}
async function play(name) {
  const a = assets.get('2:' + name);
  if (!noisy || !a || !audio) return;
  if (!a.buf) {
    const m = await ask(T.ASSET, [F.KIND, u8(2)], [F.NAME, name]).catch(() => null), d = m && m.raw(F.DATA);
    if (!d || d.length < 4) return;
    const v = new DataView(d.buffer, d.byteOffset, d.length), n = d.length >> 1;
    a.buf = audio.createBuffer(1, n, 16000);
    const s = a.buf.getChannelData(0);
    for (let i = 0; i < n; i++) s[i] = v.getInt16(i * 2, true) / 32768;
  }
  const s = audio.createBufferSource();
  s.buffer = a.buf;
  s.connect(audio.destination);
  s.start();
}
function sounds(on) {
  noisy = on;
  store('kodiak-sounds', on ? 'on' : 'off');
  $('b-sound').textContent = 'Sounds: ' + (on ? 'on' : 'off');
  $('b-sound').setAttribute('aria-pressed', on);
  if (on && !audio && window.AudioContext) audio = new AudioContext();
  if (on && audio) audio.resume();
}

/* ---------------------------------------------------------- the whiteboard */

const COLORS = ['#202024', '#d03030', '#2a64c8', '#249048', '#e89a20', '#8a48b0', '#8a5a38', '#ffffff'], WIDTHS = [2, 5, 12];
const canvas = $('board').querySelector('canvas'), pen = canvas.getContext('2d');
let color = 0, width = 5, line = null;
function blank() { pen.fillStyle = '#fff'; pen.fillRect(0, 0, 640, 400); }
function stroke(d) {
  if (!d || d.length < 6) return;
  const p = [];
  for (let i = 2; i + 3 < d.length; i += 4) p.push([num(d.subarray(i, i + 2)), num(d.subarray(i + 2, i + 4))]);
  pen.strokeStyle = pen.fillStyle = COLORS[d[0] & 7];
  pen.lineWidth = d[1]; pen.lineCap = pen.lineJoin = 'round';
  pen.beginPath();
  if (p.length === 1) { pen.arc(p[0][0], p[0][1], d[1] / 2, 0, 7); pen.fill(); } else { p.forEach((q, i) => i ? pen.lineTo(...q) : pen.moveTo(...q)); pen.stroke(); }
}
/* Drawing and guessing: the server says whose turn it is; only they are told the word. */
function guess(c, uid, m) {
  const kind = m.num(F.KIND), text = m.str(F.TEXT);
  note(c, text);
  c.game = kind === 3 ? null : { drawer: uid, word: kind === 1 ? m.str(F.BODY) : c.game && kind === 2 ? c.game.word : '', ends: kind === 4 ? 0 : Date.now() + m.num(F.COUNT) * 1000, said: kind === 1 ? '' : text };
  if (kind === 3) $('d-say').textContent = text;
  if (kind === 1 && uid === me) { play('mention'); if (c !== cur || page !== 'chat') open(c); if (!$('board').open) board(); }
  turnShown();
}
function turnShown() {
  const g = cur && cur.game, left = g ? Math.max(0, Math.round((g.ends - Date.now()) / 1000)) : 0, mine = g && g.drawer === me && g.word;
  if (!$('board').open) return;
  $('d-play').textContent = g ? 'Stop' : 'Play…';
  $('d-wipe').disabled = !(mayMod(cur) || mine);
  $('d-guess').hidden = !g || !!mine || !g.ends;
  if (g) $('d-say').textContent = mine ? `Draw this, without letters: ${g.word} (${left} s)` : g.said || `${(users.get(g.drawer) || { nick: 'Someone' }).nick} is drawing. What is it? (${left} s)`;
}
$('d-play').onclick = async () => {
  const c = cur, on = !!c.game;
  $('d-say').textContent = '';
  if (await ask(T.GUESS, [F.ROOM_ID, u32(roomOf(c))], ...(on ? [[F.KIND, u8(0)]] : [])).catch(e => { $('d-say').textContent = e.message; return null; })) turnShown();
};
$('d-guess').onsubmit = async e => {
  e.preventDefault();
  const box = $('d-word'), text = box.value.trim();
  if (!text) return;
  box.value = '';
  await ask(T.CHAT, ...where(cur), [F.TEXT, text]).catch(e => { $('d-say').textContent = e.message; });
};

const pack = pts => Uint8Array.from([color, width, ...pts.flatMap(([x, y]) => [x >> 8, x & 255, y >> 8, y & 255])]);
async function board() {
  const c = cur, room = roomOf(c);
  c.drawn = true;
  blank();
  $('d-say').textContent = '';
  $('d-wipe').onclick = () => ask(T.WIPE, [F.ROOM_ID, u32(room)]).catch(() => {});
  const send = () => { if (line && line.length) ask(T.DRAW, [F.ROOM_ID, u32(room)], [F.STROKE, pack(line)]).catch(e => { $('board').close(); note(c, e.message, 'shout'); }); };
  const at = e => { const r = canvas.getBoundingClientRect(); return [Math.max(0, Math.min(639, Math.round((e.clientX - r.left) * 640 / r.width))), Math.max(0, Math.min(399, Math.round((e.clientY - r.top) * 400 / r.height)))]; };
  canvas.onpointerdown = e => { if (c.game && !(c.game.drawer === me && c.game.word)) return; canvas.setPointerCapture(e.pointerId); line = [at(e)]; stroke(pack(line)); };
  canvas.onpointermove = e => {
    if (!line) return;
    line.push(at(e));
    stroke(pack(line.slice(-2)));
    if (line.length > 200) { send(); line = line.slice(-1); }
  };
  canvas.onpointerup = canvas.onpointercancel = () => { send(); line = null; };
  $('board').onclose = () => { c.drawn = false; line = null; };
  $('board').showModal();
  turnShown();
  const m = await ask(T.DRAWN, [F.ROOM_ID, u32(room)]).catch(() => null);
  if (m) m.all(F.STROKE).forEach(stroke);
}
$('d-close').onclick = () => $('board').close();
COLORS.forEach((c, i) => {
  const b = el('button', { type: 'button', 'aria-label': ['Black', 'Red', 'Blue', 'Green', 'Orange', 'Purple', 'Brown', 'White'][i], 'aria-pressed': String(!i), onclick: () => { color = i; [...$('d-colors').children].forEach(x => x.setAttribute('aria-pressed', x === b)); } });
  b.style.background = c;
  $('d-colors').append(b);
});
WIDTHS.forEach(w => {
  const dot = el('i'), b = el('button', { type: 'button', 'aria-label': `Line ${w} wide`, 'aria-pressed': String(w === 5), onclick: () => { width = w; [...$('d-widths').children].forEach(x => x.setAttribute('aria-pressed', x === b)); } }, dot);
  dot.style.width = dot.style.height = w + 2 + 'px';
  $('d-widths').append(b);
});

/* ---------------------------------------------------------- files */

let cwd = '', found = false;
async function files(path) {
  const m = await ask(T.LS, [F.PATH, path]).catch(e => { $('f-note').textContent = e.message; return null; });
  if (!m) return;
  cwd = path; found = false;
  $('f-path').textContent = '/' + path;
  $('f-up').disabled = !path;
  $('f-note').textContent = m.str(F.TEXT);
  $('f-put').disabled = !(perms & P.UPLOAD);
  $('f-mkdir').disabled = !(perms & P.MKDIR);
  entries(m, 'This folder is empty.');
}
function entries(m, none) {
  const list = m.all(F.ENTRY).map(d => ({ dir: d[0] === 1, size: num(d.subarray(1, 9)), name: dec.decode(d.subarray(17)) }));
  $('f-list').replaceChildren(...list.map(f => {
    const path = found || !cwd ? f.name : cwd + '/' + f.name;
    return el('button', { className: 'item' + (f.dir ? ' dir' : ''), onclick: () => f.dir ? files(path) : get(path) }, el('span', {}, f.name + (f.dir ? '/' : '')), f.dir ? null : el('small', {}, size(f.size)));
  }));
  if (!list.length) $('f-list').append(el('p', { className: 'empty' }, none));
}
async function get(path) {
  const m = await ask(T.GET, [F.PATH, path], [F.OFFSET, u64(0)]).catch(e => { $('f-note').textContent = e.message; return null; });
  // the server marks it as a file to save; with a download attribute here Chrome would allow only the first one
  if (m) el('a', { href: '/get/' + hex(m.raw(F.TOKEN)) }).click();
}
async function put(file) {
  const where = cwd, say = t => { $('f-note').textContent = t; };
  const m = await ask(T.PUT, [F.PATH, (where ? where + '/' : '') + file.name], [F.SIZE, u64(file.size)]).catch(e => { say(e.message); return null; });
  if (!m) return;
  const from = num(m.raw(F.OFFSET) || u8(0)), x = new XMLHttpRequest(), bar = $('f-prog');
  bar.hidden = false; bar.value = 0;
  x.upload.onprogress = e => { bar.value = e.total ? e.loaded / e.total : 0; };
  x.onloadend = () => {
    bar.hidden = true;
    say(x.status === 200 ? `${file.name} was uploaded.` : x.responseText || 'The upload did not finish. Choose the file again to go on from where it stopped.');
    if (cwd === where && !found) files(where).then(() => { if (x.status === 200) say(`${file.name} was uploaded.`); });
  };
  x.open('POST', '/put/' + hex(m.raw(F.TOKEN)));
  x.setRequestHeader('Content-Type', 'application/octet-stream');
  x.send(file.slice(from));
}
function choose(accept, then) {
  const i = $('pick');
  i.accept = accept; i.value = '';
  i.onchange = () => { if (i.files[0]) then(i.files[0]); };
  i.click();
}
$('f-up').onclick = () => files(found ? cwd : cwd.split('/').slice(0, -1).join('/'));
$('f-put').onclick = () => choose('', put);
$('f-mkdir').onclick = async () => {
  const r = await dialog('New folder', [{ label: 'Name', max: 200 }], ['Cancel', 'Make it']);
  if (r && r.v[0]) ask(T.MKDIR, [F.PATH, (cwd ? cwd + '/' : '') + r.v[0]]).then(() => files(cwd)).catch(e => { $('f-note').textContent = e.message; });
};
$('f-search').onclick = async () => {
  const r = await dialog('Search', [{ label: 'Part of a name', max: 100 }], ['Cancel', 'Search']);
  const m = r && r.v[0] && await ask(T.FIND, [F.TEXT, r.v[0]]).catch(e => { $('f-note').textContent = e.message; return null; });
  if (!m) return;
  found = true;
  $('f-path').textContent = `Found for "${r.v[0]}"`;
  $('f-note').textContent = '';
  $('f-up').disabled = false;
  entries(m, 'Nothing was found.');
};

/* ---------------------------------------------------------- news */

let post = null;
async function news() {
  const m = await ask(T.NEWS).catch(() => null);
  const all = m ? m.all(F.POST).map(d => { const n = num(d.subarray(16, 18)); return { id: num(d.subarray(0, 4)), parent: num(d.subarray(4, 8)), when: num(d.subarray(8, 16)), by: dec.decode(d.subarray(18, 18 + n)), subject: dec.decode(d.subarray(18 + n)) }; }) : [];
  const ids = new Set(all.map(p => p.id)), out = [];
  const walk = (parent, depth) => all.filter(p => (ids.has(p.parent) ? p.parent : 0) === parent).sort((a, b) => depth ? a.when - b.when : b.when - a.when).forEach(p => { out.push([p, depth]); walk(p.id, depth + 1); });
  walk(0, 0);
  $('n-list').replaceChildren(...out.map(([p, d]) => el('button', { className: 'item' + (d ? ' d' + Math.min(d, 3) : ''), onclick: () => read(p.id) }, el('span', {}, p.subject), el('small', {}, `${p.by}, ${new Date(p.when * 1000).toLocaleDateString()}`))));
  if (!out.length) $('n-list').append(el('p', { className: 'empty' }, m ? 'The news board is empty.' : 'You are not allowed to read the news here.'));
  $('n-new').disabled = $('n-reply').disabled = !(perms & P.POST);
}
async function read(id) {
  const m = await ask(T.READ, [F.NEWS_ID, u32(id)]).catch(() => null);
  if (!m) return;
  post = { id, subject: m.str(F.SUBJECT) };
  $('n-post').replaceChildren(el('h3', {}, post.subject), el('p', { className: 'fine' }, `${m.str(F.AUTHOR)}, ${new Date(m.num(F.TIME) * 1000).toLocaleString()}`), '\n', ...rich(m.str(F.BODY)));
  $('n-post').hidden = $('n-reply').hidden = false;
}
async function write(parent, subject) {
  const r = await dialog(parent ? 'Reply' : 'New post', [{ label: 'Subject', value: subject, max: 150 }, { label: 'Text', lines: true, max: 60000 }], ['Cancel', 'Post']);
  if (r) ask(T.POST, [F.PARENT, u32(parent)], [F.SUBJECT, r.v[0]], [F.BODY, r.v[1]]).then(news).catch(e => dialog('News', [e.message], ['OK']));
}
$('n-new').onclick = () => write(0, '');
$('n-reply').onclick = () => write(post.id, /^re:/i.test(post.subject) ? post.subject : 'Re: ' + post.subject);

/* ---------------------------------------------------------- administering */

const PERMS = ['Chat', 'Private messages', 'Download', 'Upload', 'Create folders', 'Delete files', 'Read news', 'Post news', 'Delete news', 'Disconnect and mute people', 'Announcements', 'Make rooms', 'Accounts and settings'];
let tabOf = '';
const say = t => { $('a-say').textContent = t || ''; };
/* A change; the list is read again when it worked. */
const change = (...a) => ask(...a).then(() => { say(''); return admin(); }).catch(e => say(e.message));
function admin(which) {
  const tabs = [...(perms & P.ACCOUNTS ? ['Accounts', 'Invites', 'Settings', 'Log'] : []), ...(perms & P.KICK ? ['Bans'] : []), ...(perms & P.ANNOUNCE ? ['Announce'] : [])];
  if (typeof which === 'string') { tabOf = which; say(''); }
  if (!tabs.includes(tabOf)) tabOf = tabs[0];
  $('a-tabs').replaceChildren(...tabs.map(t => el('button', { type: 'button', 'aria-pressed': String(t === tabOf), onclick: () => admin(t) }, t)));
  return ({ Accounts: accounts, Invites: invites, Settings: config, Log: serverLog, Bans: bans, Announce: announce }[tabOf] || (() => {}))().catch(e => say(e.message));
}
const listed = (rows, none, ...buttons) => {
  $('a-list').replaceChildren(...(rows.length ? rows : [el('p', { className: 'empty' }, none)]));
  $('a-row').replaceChildren(...buttons);
};
const item = (text, small, onclick) => el('button', { type: 'button', className: 'item', onclick }, el('span', {}, text), el('small', {}, small));

async function accounts() {
  const m = await ask(T.ACCTS);
  listed(m.all(F.ACCOUNT).map(d => {
    const p = num(d.subarray(0, 4)) % 0x80000000, waits = num(d.subarray(0, 4)) >= 0x80000000, name = dec.decode(d.subarray(4));
    return item(name, waits ? 'waits for approval' : p & P.ACCOUNTS ? 'administrator' : p & P.KICK ? 'moderator' : 'member', () => account(name, p, waits));
  }), 'There are no accounts.', el('button', { onclick: () => account('', 2271) }, 'New account…'));
}
async function account(name, p, waits) {
  const r = await dialog(name || 'New account', [...(name ? [] : [{ label: 'Account name', max: 32 }]), { label: name ? 'New password (empty to leave it as it is)' : 'Password (at least 8 characters)', type: 'password', max: 200 },
    ...PERMS.map((label, i) => ({ label, type: 'checkbox', on: p >> i & 1 }))], ['Cancel', ...(name ? ['Delete…'] : []), waits ? 'Approve' : 'Save']);
  if (!r) return;
  if (r.button === 'Delete…') {
    if (await dialog('Delete ' + name, ['Delete this account for good? Whoever uses it is disconnected.'], ['Cancel', 'Delete'])) await change(T.DELACCT, [F.LOGIN, name]);
    return;
  }
  const v = name ? [name, ...r.v] : r.v;
  await change(T.SETACCT, [F.LOGIN, v[0]], [F.PASSWORD, v[1]], [F.PERMS, u32(v.slice(2).reduce((a, on, i) => a + (on ? 2 ** i : 0), 0))]);
}

async function invites() {
  const m = await ask(T.INVITES);
  listed(m.all(F.INVITE).map(d => {
    const [code, by] = dec.decode(d.subarray(12)).split('\n'), n = num(d.subarray(0, 4));
    return item(code, `for ${n} more, until ${new Date(num(d.subarray(4, 12)) * 1000).toLocaleDateString()}, by ${by}`, () => invited(code));
  }), 'There are no open invites.', el('button', { onclick: async () => {
    const r = await dialog('New invite', [{ label: 'How many people may use it', value: '1', max: 3 }, { label: 'Good for how many days', value: '7', max: 3 }], ['Cancel', 'Make it']);
    if (!r) return;
    const n = await ask(T.INVITE, [F.COUNT, u32(Math.max(1, parseInt(r.v[0]) || 1))], [F.TIME, u64(Math.max(1, parseInt(r.v[1]) || 7))]).catch(e => { say(e.message); return null; });
    if (n) { await admin(); invited(n.str(F.INVITE)); }
  } }, 'New invite…'));
}
async function invited(code) {
  const link = `${location.origin}/#invite=${code}`, r = await dialog('Invite', ['Whoever opens this link can make an account here. In the Kodiak program, Register asks for the code at the end of it.', { label: 'Link', value: link }], ['Close', 'Withdraw', ...(navigator.share ? ['Share'] : navigator.clipboard ? ['Copy'] : [])]);
  if (!r) return;
  if (r.button === 'Withdraw') await change(T.UNINVITE, [F.INVITE, code]);
  else if (r.button === 'Share') navigator.share({ url: link }).catch(() => {});
  else navigator.clipboard.writeText(link).then(() => say('Copied.')).catch(() => say('It could not be copied.'));
}

async function config() {
  const m = await ask(T.CONFIG);
  listed(m.all(F.SETTING).map(d => {
    const [key, kind, help, ...rest] = dec.decode(d).split('\n'), value = rest.join('\n');
    return item(key, value.length > 40 ? value.slice(0, 40).replace(/\n/g, ' ') + '…' : value.replace(/\n/g, ' ') || '(empty)', async () => {
      const pick = kind === 'yesno' ? ['yes', 'no'] : kind.includes('|') ? kind.split('|') : null;
      const r = await dialog(key, [help, { label: 'Value', value, choose: pick, lines: kind === 'lines', max: 8000 }], ['Cancel', 'Set']);
      if (r) await change(T.SETCONFIG, [F.NAME, key], [F.TEXT, r.v[0]]);
    });
  }), 'There is nothing to set.');
}
async function serverLog() {
  const m = await ask(T.LOG);
  listed(m.all(F.LINE).reverse().map(d => el('p', { className: 'logline' }, el('small', {}, new Date(num(d.subarray(0, 8)) * 1000).toLocaleString() + ' '), dec.decode(d.subarray(11 + num(d.subarray(9, 11)))))), 'Nothing has been written down yet.', el('button', { onclick: () => admin() }, 'Read it again'));
}
async function bans() {
  const m = await ask(T.BANS);
  listed(m.all(F.BAN).map(d => {
    const [ip, login, who, reason, by] = dec.decode(d.subarray(8)).split('\n');
    return item(who || login || ip, `${ip}${login ? ', ' + login : ''}`, async () => {
      if (await dialog(who || login || ip, [`Address ${ip}${login ? ', account ' + login : ''}. Banned by ${by} on ${new Date(num(d.subarray(0, 8)) * 1000).toLocaleString()}${reason ? ': ' + reason : '.'}`], ['Close', 'Lift the ban'])) await change(T.UNBAN, [F.TIME, d.slice(0, 8)]);
    });
  }), 'Nobody is banned.');
}
async function announce() {
  listed([el('p', { className: 'empty' }, 'An announcement appears in red in everyone’s main chat.')], '', el('button', { onclick: async () => {
    const r = await dialog('Announcement', [{ label: 'For everyone on the server', max: 500 }], ['Cancel', 'Send']);
    if (r && r.v[0].trim()) ask(T.ANNOUNCE, [F.TEXT, r.v[0]]).then(() => say('Sent.')).catch(e => say(e.message));
  } }, 'Write one…'));
}

/* ---------------------------------------------------------- saying things */

async function send() {
  const box = $('line'), text = box.value.trim(), c = cur, pm = isPm(c);
  if (!text) return;
  const emote = text.startsWith('/me ') && !pm, body = emote ? text.slice(4) : text;
  let ok;
  if (pm) {
    if (!c.uid && !c.login) { note(c, 'That person is no longer connected.', 'shout'); return; }
    ok = await attempt(T.PM, c.uid ? [F.USER_ID, u32(c.uid)] : [F.LOGIN, c.login], [F.TEXT, body]);
    if (ok) push(c, { nick, text: body, mine: true });
    if (ok && ok.num(F.FLAGS) & 1 && !c.away) { c.away = true; note(c, `${c.title} is away. What you write waits on the server until they are back.`); }
  } else if (roomOf(c) && /^\/topic( |$)/.test(text)) ok = await attempt(T.TOPIC, ...where(c), [F.TEXT, text.slice(7)]);
  else ok = await attempt(T.CHAT, ...where(c), [F.TEXT, body], ...(emote ? [[F.EMOTE, u8(1)]] : []), ...(answering ? [[F.REPLY_TO, unhex(answering.id)]] : []));
  if (ok) {                                                     // what was refused stays in the box
    if (c === cur && box.value.trim() === text) box.value = '';
    reply(null);
  }
}
$('say').onsubmit = e => { e.preventDefault(); send(); };
$('reply').lastElementChild.onclick = () => reply(null);
let typed = 0, tab = null;
$('line').oninput = () => {
  tab = null;
  if (!cur || Date.now() - typed < 2500 || !$('line').value || $('line').value[0] === '/') return;
  if (isPm(cur) && !cur.uid) return;
  typed = Date.now();
  tell(T.TYPING, personOf(cur) ? [F.USER_ID, u32(personOf(cur))] : [F.ROOM_ID, u32(roomOf(cur))]);
};
$('line').onkeydown = e => {
  const box = $('line');
  if (e.key === 'ArrowUp' && !box.value) {
    const it = cur.items.filter(i => i.mine && i.id).pop();
    if (it) { e.preventDefault(); edit(it); }
  } else if (e.key === 'Tab' && !e.shiftKey && box.value && !box.value.endsWith(' ')) {
    const at = tab ? tab.at : box.value.lastIndexOf(' ') + 1, stem = tab ? tab.stem : box.value.slice(at).toLowerCase();
    const names = (cur.members || [...users.keys()]).map(i => users.get(i)).filter(u => u && u.id !== me && u.nick.toLowerCase().startsWith(stem)).map(u => u.nick);
    if (!names.length) return;
    e.preventDefault();
    tab = { at, stem, n: tab ? tab.n + 1 : 0 };
    box.value = box.value.slice(0, at) + names[tab.n % names.length] + (at ? ' ' : ': ');
  } else if (e.key === 'Escape' && answering) reply(null);
};
$('b-emoji').onclick = () => {
  const box = $('emoji');
  box.hidden = !box.hidden;
  box.replaceChildren(...[...assets.values()].filter(a => a.kind === 1 && a.url).map(a => el('button', { type: 'button', title: `:${a.name}:`, 'aria-label': a.name, onclick: () => { $('line').value += `:${a.name}: `; box.hidden = true; $('line').focus(); } }, el('img', { src: a.url, alt: '' }))));
  if (!cur || isPm(cur)) return;
  // the soundboard: everyone in the room hears it
  const c = cur, all = [...assets.values()].filter(a => a.kind === 2);
  if (all.length) box.append(el('h3', {}, 'Sounds'), ...all.map(a => el('button', { type: 'button', onclick: () => attempt(T.CHAT, ...where(c), [F.TEXT, 'plays ' + a.name], [F.EMOTE, u8(1)], [F.NAME, a.name]) }, a.name)));
};
$('b-pic').onclick = () => choose('image/*', async file => {
  const c = cur, pm = personOf(c), img = await createImageBitmap(file).catch(() => null);
  if (!img) return note(c, 'That is not a picture this browser can read.', 'shout');
  const k = Math.min(1, 240 / img.width, 180 / img.height), w = Math.max(1, Math.round(img.width * k)), h = Math.max(1, Math.round(img.height * k));
  const x = el('canvas', { width: w, height: h }).getContext('2d');
  x.fillStyle = '#fff'; x.fillRect(0, 0, w, h);
  x.imageSmoothingQuality = 'high';
  x.drawImage(img, 0, 0, w, h);
  const s = x.getImageData(0, 0, w, h).data, d = new Uint8Array(4 + w * h * 3);
  d.set(u16(w)); d.set(u16(h), 2);
  for (let i = 0, o = 4; i < s.length; i += 4) { d[o++] = s[i]; d[o++] = s[i + 1]; d[o++] = s[i + 2]; }
  const ok = await attempt(T.PICTURE, pm ? [F.USER_ID, u32(pm)] : [F.ROOM_ID, u32(roomOf(c))], [F.DATA, d]);
  if (ok && pm) push(c, { nick, text: '[picture]', pic: picture(w, h, d.subarray(4), 3), mine: true });
});

/* ---------------------------------------------------------- coming and going */

function connect(who, again) {
  last = who;
  inbox = new Uint8Array(0);
  queue.length = 0;
  waiting.clear();
  const s = ws = new WebSocket(`wss://${location.host}/ws`);
  s.binaryType = 'arraybuffer';
  s.onmessage = e => received(new Uint8Array(e.data));
  s.onclose = () => {
    if (ws !== s) return;
    ws = null;
    for (const [, no] of waiting.values()) no(new Error('The connection was lost.'));
    waiting.clear();
    if (!last) return;
    if ($('app').hidden) { last = null; $('l-say').textContent = 'The server could not be reached.'; return; }
    $('lost').hidden = false;
    clearTimeout(away);
    away = setTimeout(() => connect(last, true), Math.min(60, 2 ** retry++ * 2) * 1000);
  };
  s.onopen = () => login(who, again).catch(e => {
    const later = again && (!e.code || e.code === 6);           // worth another try: lost again, or full
    if (later) { s.close(); return; }
    last = null;
    bye(e.message);
  });
}

async function login(who, again) {
  const m = await ask(T.LOGIN, [F.VERSION, u16(1)], [F.LOGIN, who.login], [F.PASSWORD, who.pass], [F.NICK, who.nick], [F.ICON, u16(0)]);
  me = m.num(F.USER_ID); perms = m.num(F.PERMS); nick = m.str(F.NICK);
  $('s-name').textContent = m.str(F.SERVER) || 'Kodiak';
  const flags = m.num(F.FLAGS);
  if (flags & 1) {
    const b = await ask(T.BANNER), text = b.str(F.TEXT);
    if (flags & 2) {
      const r = again || await dialog('Welcome', [text], ['No', 'I accept']);
      if (!r) { last = null; bye('This server wants its welcome text accepted.'); return; }
      await ask(T.AGREE);
    } else if (!again && store('kodiak-welcome') !== text) { dialog('Welcome', [text], ['OK']); store('kodiak-welcome', text); }
  }
  const back = again ? [...convs.values()].filter(roomOf) : [];
  for (const [k, c] of [...convs]) if (k !== 'main' && !c.login) convs.delete(k); else if (c.login) c.uid = 0;       // people's numbers are new after coming back
  $('b-admin').hidden = !(perms & (P.KICK | P.ACCOUNTS));
  const main = conv('main', 'Main Chat');
  main.items = main.items.filter(i => i.note);
  retry = 0;
  $('login').hidden = true; $('app').hidden = false; $('lost').hidden = true;
  users.clear(); assets.clear();
  const list = await ask(T.USERS);
  list.all(F.USER).forEach(parseUser);
  list.all(F.STATUS).forEach(d => { const u = users.get(num(d.subarray(0, 4))); if (u) u.away = num(d.subarray(4)) & 1; });
  if (again) { note(main, 'Back again.'); lookAgain(); if (page === 'chat' && !(cur && isPm(cur) && convs.has(cur.key))) open(main); } else {
    if (m.str(F.MOTD)) note(main, m.str(F.MOTD));
    open(main);
    if (matchMedia('(max-width: 600px)').matches) $('app').classList.remove('in');
  }
  const a = await ask(T.ASSETS).catch(() => null);
  if (a) await Promise.all(a.all(F.ASSET).map(d => asset(d[0], dec.decode(d.subarray(9)), 1)));
  await history(main);
  if (back.length) {
    const r = await ask(T.ROOMS).catch(() => null);
    for (const d of r ? r.all(F.ROOM) : []) {
      const old = back.find(c => c.title === dec.decode(d.subarray(8)));
      if (old) await enter(num(d.subarray(0, 4)), old.password || '', true);
    }
  }
  people();
}

function bye(why) {
  const s = ws;
  ws = null;
  clearTimeout(away);
  if (s) s.close();
  for (const id of ['dlg', 'board']) if ($(id).open) $(id).close();
  convs.clear(); users.clear();
  cur = null; page = 'chat'; retry = 0;
  $('app').hidden = true; $('app').classList.remove('in');
  $('login').hidden = false;
  $('l-say').textContent = why || '';
  document.title = 'Kodiak';
}

$('login').onsubmit = e => {
  e.preventDefault();
  if (ws) return;
  const who = { nick: $('l-nick').value.trim(), login: $('l-login').value.trim(), pass: $('l-pass').value };
  store('kodiak-nick', who.nick); store('kodiak-login', who.login);       // never the password
  $('l-pass').value = ''; $('l-say').textContent = '';
  if (noisy) sounds(true);
  connect(who, false);
};
/* A new account, with an invite or where the server lets anyone make one. */
let invite = (/^#invite=([a-z0-9]+)$/i.exec(location.hash) || [])[1] || '';
async function newAccount() {
  if (ws) return;
  const r = await dialog('New account', [invite ? 'You were invited to this server. Choose a name to log in with and a password.' : 'Some servers let anyone make an account; others want an invite code.',
    { label: 'Account name', max: 32 }, { label: 'Password (at least 8 characters)', type: 'password', max: 200 }, { label: 'The password again', type: 'password', max: 200 }, { label: 'Invite code, if you have one', value: invite, max: 200 }], ['Cancel', 'Make it']);
  if (!r) return;
  const [name, pass, twice, code] = r.v, say = t => { $('l-say').textContent = t; };
  if (pass !== twice) return say('The two passwords are not the same.');
  const s = ws = new WebSocket(`wss://${location.host}/ws`);
  let answered = false;
  s.binaryType = 'arraybuffer';
  inbox = new Uint8Array(0); queue.length = 0; waiting.clear();
  s.onmessage = e => received(new Uint8Array(e.data));
  s.onclose = () => { if (ws === s) ws = null; if (!answered) say('The server could not be reached.'); };
  s.onopen = async () => {
    try {
      const m = await ask(T.REGISTER, [F.LOGIN, name], [F.PASSWORD, pass], ...(code.trim() ? [[F.INVITE, code.trim().replace(/^.*invite=/, '')]] : []));
      say(m.str(F.TEXT));
      invite = '';
      history_clean();
      $('l-login').value = name.trim().toLowerCase();
      if (!$('l-nick').value) $('l-nick').value = name.trim();
      $('l-pass').value = pass;
    } catch (e) { say(e.message); }
    answered = true;
    ws = null;
    s.close();
  };
}
const history_clean = () => window.history.replaceState(null, '', location.pathname);
$('l-new').onclick = newAccount;
if (invite) newAccount();
$('b-leave').onclick = () => { last = null; bye(''); };
$('b-back').onclick = () => { $('app').classList.remove('in'); badges(); };
$('b-sound').onclick = () => sounds(!noisy);
document.querySelectorAll('[data-page]').forEach(b => { b.onclick = () => { show(b.dataset.page); if (page === 'files') files(cwd); if (page === 'news') { $('n-post').hidden = $('n-reply').hidden = true; news(); } if (page === 'people') { cur = convs.get('main'); people(); } if (page === 'admin') admin(); }; });
document.addEventListener('visibilitychange', () => { if (!document.hidden && cur && page === 'chat') { cur.unread = 0; badges(); } if (!document.hidden && last && !ws) { clearTimeout(away); connect(last, true); } });
setInterval(() => { if (ws && ws.readyState === 1 && me) ask(T.PING).catch(() => {}); }, 45000);
setInterval(() => { typing(); turnShown(); }, 1000);
$('l-nick').value = store('kodiak-nick');
$('l-login').value = store('kodiak-login');
if (noisy) { $('b-sound').textContent = 'Sounds: on'; $('b-sound').setAttribute('aria-pressed', 'true'); }
})();
