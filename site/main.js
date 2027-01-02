{
  const header = document.querySelector('.nav-home');
  const toggle = header.querySelector('.nav-menu-toggle');
  const links = document.getElementById('home-navigation');
  const mobileInstall = header.querySelector('.nav-cta-mobile');
  const desktopInstall = header.querySelector('.nav-cta-desktop');
  const isOpen = () => toggle.getAttribute('aria-expanded') === 'true';
  const setOpen = open => toggle.setAttribute('aria-expanded', String(open));

  toggle.addEventListener('click', () => setOpen(!isOpen()));
  document.addEventListener('keydown', event => {
    if (event.key === 'Escape' && isOpen()) {
      setOpen(false);
      toggle.focus();
    }
  });
  document.addEventListener('focusin', event => {
    if (isOpen() && !header.contains(event.target)) setOpen(false);
  });
  document.addEventListener('click', event => {
    if (!isOpen() || toggle.contains(event.target)) return;
    const control = event.target.closest('a, button, [tabindex]');
    if (links.contains(event.target) && !control) return;
    const active = document.activeElement;
    setOpen(false);
    if (!control && (active === document.body || links.contains(active))) {
      toggle.focus({ preventScroll: true });
    }
  });
  const desktop = matchMedia('(min-width: 801px)');
  function syncNav() {
    // Capture focus before changing which controls are visible.
    const active = document.activeElement;
    header.classList.toggle('nav-mobile', !desktop.matches);
    setOpen(false);
    if (desktop.matches) {
      if (active === mobileInstall) desktopInstall.focus();
      if (active === toggle) links.querySelector('a').focus();
    } else if (links.contains(active)) {
      (active === desktopInstall ? mobileInstall : toggle).focus();
    }
  }
  desktop.addEventListener('change', syncNav);
  syncNav();
  header.classList.add('nav-ready');
}

const video = document.getElementById('promo-video');
const sound = document.getElementById('promo-sound');
const reducedMotion = matchMedia('(prefers-reduced-motion: reduce)');
let userPaused = false;
let userMuted = false;
let inView = false;

function setMuted(muted) {
  video.muted = muted;
  sound.textContent = muted ? 'Sound off · Click for audio' : 'Mute';
  sound.setAttribute('aria-pressed', String(!muted));
}

async function playPromo(autoplay = false) {
  try {
    await video.play();
  } catch (error) {
    if (autoplay && error.name === 'NotAllowedError' && !video.muted &&
        inView && !userPaused && !reducedMotion.matches) {
      setMuted(true);
      await playPromo();
    } else if (error.name !== 'AbortError') {
      console.warn('Promo playback failed', error);
    }
  }
}

function updatePlayback() {
  if (!inView) {
    video.pause();
  } else if (video.paused && !reducedMotion.matches && !userPaused) {
    setMuted(userMuted);
    playPromo(true);
  }
}

new IntersectionObserver(([entry]) => {
  inView = entry.isIntersecting && entry.intersectionRatio >= 0.35;
  updatePlayback();
}, { threshold: 0.35 }).observe(video);

video.addEventListener('click', () => {
  userPaused = !video.paused;
  if (userPaused) {
    video.pause();
  } else {
    playPromo();
  }
});
video.addEventListener('keydown', event => {
  if (event.key === ' ' || event.key === 'Enter') {
    event.preventDefault();
    if (!event.repeat) video.click();
  }
});
sound.addEventListener('click', () => {
  userMuted = !video.muted;
  setMuted(userMuted);
  if (!userMuted) {
    userPaused = false;
    playPromo();
  }
});

const frames = document.querySelectorAll('.bg-frame');
function showFrame(index) {
  frames.forEach((frame, i) => frame.classList.toggle('is-active', i === index));
}
const backgrounds = new IntersectionObserver(entries => {
  for (const entry of entries) {
    if (entry.isIntersecting) showFrame(Number(entry.target.dataset.bg));
  }
}, { rootMargin: '-35% 0px -35% 0px' });

function updateBackgrounds() {
  if (reducedMotion.matches) {
    backgrounds.disconnect();
    showFrame(0);
  } else {
    document.querySelectorAll('[data-bg]').forEach(section => backgrounds.observe(section));
  }
}
updateBackgrounds();
reducedMotion.addEventListener('change', () => {
  if (reducedMotion.matches) video.pause();
  else updatePlayback();
  updateBackgrounds();
});

const copy = document.getElementById('copy-btn');
const commands = document.getElementById('clone-cmd');
let reset;
copy.addEventListener('click', async () => {
  let copied = false;
  try {
    await navigator.clipboard.writeText(commands.textContent);
    copied = true;
  } catch {
    const field = document.createElement('textarea');
    field.value = commands.textContent;
    field.readOnly = true;
    field.className = 'copy-fallback';
    document.body.append(field);
    field.select();
    try {
      copied = document.execCommand('copy');
    } catch {
      copied = false;
    }
    field.remove();
    copy.focus();
    if (!copied) window.getSelection().selectAllChildren(commands);
  }
  copy.textContent = copied ? 'Copied' : 'Copy manually';
  clearTimeout(reset);
  reset = setTimeout(() => copy.textContent = 'Copy', 2000);
});
