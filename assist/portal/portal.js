const $ = (id) => document.getElementById(id);
const views = ['login', 'connect', 'waiting', 'active'];
const errors = {
  login: '动态密码不对，或已经用过',
  limited: '尝试太多次，请稍后再试',
  code: '连接码无效或已过期',
  denied: '对方没有允许',
  timeout: '对方没有回应',
  closed: '对方已断开',
};


// Shows what was typed in the six places. The last digit sends it.
function draw(input) {
  input.value = input.value.replace(/\D/g, '').slice(0, 6);
  [...input.nextElementSibling.children].forEach((cell, i) => {
    cell.textContent = input.value[i] ?? '';
    cell.className = i < input.value.length ? 'filled' : i === input.value.length ? 'next' : '';
  });
}

function show(name, error = '') {
  for (const view of views) $(view).hidden = view !== name;
  $('error').textContent = errors[error] ?? (error ? '暂时连不上，请重试' : '');
  $(name).querySelector('input')?.focus();
}

async function call(path, body) {
  const response = await fetch('/assist/' + path, {
    method: body === undefined ? 'GET' : 'POST',
    cache: 'no-store',
    headers: body === undefined ? {} : { 'Content-Type': 'application/json' },
    body: body === undefined ? undefined : JSON.stringify(body),
  });
  return response.json();
}

let polling = 0;
async function refresh(error = '') {
  clearTimeout(polling);
  let status;
  try {
    status = await call('state');
  } catch {
    $('error').textContent = '暂时连不上，请重试';
    polling = setTimeout(refresh, 3000);
    return;
  }
  if (status.state !== 'active') try { sessionStorage.removeItem('trTrace'); } catch {} // See viewer.js.
  const waiting = !$('waiting').hidden;
  if (status.state === 'active') {
    if (waiting) {
      location.assign('/');
      return;
    }
    $('hostName').textContent = status.name;
    show('active');
  } else if (status.state === 'requested') {
    if (!waiting) show('waiting');
  } else {
    show(status.state === 'login' ? 'login' : 'connect', status.reason || error);
    return;
  }
  polling = setTimeout(refresh, status.state === 'requested' ? 700 : 3000);
}

for (const [view, id] of [['login', 'totp'], ['connect', 'code']]) {
  const input = $(id);
  const send = async () => {
    if (input.value.length < 6 || input.disabled) return;
    input.disabled = true;
    let error = '';
    try {
      const result = await call(view, { code: input.value });
      error = result.error ?? '';
      if (!error && view === 'connect') show('waiting'); // The desktop opens by itself from here, however fast the host is.
    } catch {
      error = 'network';
    }
    input.disabled = false;
    input.value = '';
    draw(input);
    if (error && !(view === 'connect' && error === 'login')) show(view, error); // The login may have run out meanwhile.
    else await refresh();
  };
  draw(input);
  // New digits always go to the end, wherever the field is clicked.
  for (const event of ['focus', 'click']) input.addEventListener(event, () => input.setSelectionRange(6, 6));
  input.addEventListener('input', () => { draw(input); send(); });
  $(view).addEventListener('submit', (event) => { event.preventDefault(); send(); });
}
document.addEventListener('input', () => { $('error').textContent = ''; });
for (const id of ['cancel', 'end']) {
  $(id).addEventListener('click', async () => {
    try { await call('end', {}); } catch {}
    refresh();
  });
}
refresh();
