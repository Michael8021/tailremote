const $ = (id) => document.getElementById(id);
const views = ['login', 'connect', 'waiting', 'active'];
const errors = {
  password: '密码不对',
  limited: '尝试太多次，请稍后再试',
  code: '连接码无效或已过期',
  denied: '对方没有允许',
  timeout: '对方没有回应',
  closed: '对方已断开',
};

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

async function submit(event, path, body, view) {
  event.preventDefault();
  const button = event.target.querySelector('button');
  button.disabled = true;
  try {
    const result = await call(path, body);
    if (result.error) show(view, result.error);
    else {
      if (path === 'connect') show('waiting'); // The desktop opens by itself from here, however fast the host is.
      await refresh();
    }
  } catch {
    show(view, 'network');
  } finally {
    button.disabled = false;
  }
}

$('login').addEventListener('submit', (event) => {
  const password = $('password').value;
  $('password').value = '';
  submit(event, 'login', { password }, 'login');
});
$('connect').addEventListener('submit', (event) => {
  submit(event, 'connect', { code: $('code').value.replace(/\D/g, '') }, 'connect');
});
$('code').addEventListener('input', () => {
  const digits = $('code').value.replace(/\D/g, '').slice(0, 6);
  $('code').value = digits.length > 3 ? digits.slice(0, 3) + ' ' + digits.slice(3) : digits;
});
document.addEventListener('input', () => { $('error').textContent = ''; });
for (const id of ['cancel', 'end']) {
  $(id).addEventListener('click', async () => {
    try { await call('end', {}); } catch {}
    $('code').value = '';
    refresh();
  });
}
refresh();
