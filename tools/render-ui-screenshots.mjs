#!/usr/bin/env node
/**
 * Render deterministic screenshots of the real Moonlight Tizen web UI.
 *
 * This tool only injects fixture data into the browser DOM. It does not modify
 * application files, settings, IndexedDB, host records, or streaming state.
 *
 * Requirements (from the repository root):
 *   npm install --no-save playwright
 *   npx playwright install chromium
 *
 * Usage:
 *   node tools/render-ui-screenshots.mjs
 *   node tools/render-ui-screenshots.mjs --scenario hosts
 *   node tools/render-ui-screenshots.mjs --scenario apps --theme original
 *   node tools/render-ui-screenshots.mjs --output /tmp/moonlight-shots
 *
 * Scenarios: all, settings, hosts, stream, stream-menu, stream-transition, apps, audio, gamepad.
 */
import { chromium } from 'playwright';
import { resolve } from 'node:path';
import { pathToFileURL } from 'node:url';
import { mkdir, readFile } from 'node:fs/promises';

const args = process.argv.slice(2);
function option(name, fallback) {
  const index = args.indexOf(name);
  return index >= 0 && args[index + 1] ? args[index + 1] : fallback;
}

const scenario = option('--scenario', 'all').toLowerCase();
const theme = option('--theme', 'original');
const outputDir = resolve(option('--output', 'res/screenshots'));
const indexUrl = pathToFileURL(resolve('wasm/index.html')).href;
const platformProbeSource = await readFile(resolve('res/platform.js'), 'utf8');
const platformStartupScript = [
  'window.tizen = {',
  '  application: { getCurrentApplication: function() { return { getRequestedAppControl: function() { return null; } }; } },',
  '  systeminfo: { getCapability: function(name) { return name === "http://tizen.org/feature/platform.version" ? "6.0.0" : null; } }',
  '};',
  platformProbeSource,
  'window.MoonlightPlatformProbe.initializeApplicationBackend();'
].join('\n');
const scenarios = ['settings', 'hosts', 'stream', 'stream-menu', 'stream-transition', 'apps', 'audio', 'gamepad'];
if (scenario !== 'all' && !scenarios.includes(scenario)) {
  throw new Error('Unknown scenario "' + scenario + '". Use: all, ' + scenarios.join(', '));
}
if (!['original', 'black-orange', 'graphite-red', 'forest', 'midnight-violet'].includes(theme)) {
  throw new Error('Unknown theme: ' + theme);
}

const steamGame = (title, appId) => ({
  title,
  image: 'https://shared.akamai.steamstatic.com/store_item_assets/steam/apps/' +
    appId + '/library_600x900_2x.jpg'
});
const games = [
  {
    title: 'Desktop',
    image: 'https://www.techspot.com/articles-info/3211/images/2026-12-16-image-3.jpg',
    objectPosition: '25% 65%'
  },
  steamGame('The Witcher 3: Wild Hunt', 292030),
  steamGame('Forza Horizon 5', 1551360),
  {
    title: 'Retrobat',
    image: 'https://www.retrobat.org/wp-content/uploads/2026/04/retrobat_wizard.webp'
  },
  steamGame('Red Dead Redemption 2', 1174180),
  {
    title: 'Prince of Persia: The Forgotten Sands',
    image: 'https://cdn2.steamgriddb.com/grid/bf09e894923f07692435e793d24d6fb9.png'
  },
  {
    title: 'Castlevania: Lords of Shadow – Ultimate Edition',
    image: 'https://cdn2.steamgriddb.com/grid/7b4eaedc069fb12ccde4ebe79d494dbc.png'
  },
  steamGame('Grand Theft Auto V', 271590),
  steamGame('Sekiro: Shadows Die Twice', 814380),
  steamGame('Hogwarts Legacy', 990080),
  steamGame('Resident Evil 4', 2050650),
  steamGame('God of War', 1593500),
  steamGame('Horizon Zero Dawn', 1151640),
  steamGame('Marvel’s Spider-Man Remastered', 1817070),
  steamGame('Starfield', 1716740),
  {
    title: 'Sine Mora EX',
    image: 'https://cdn2.steamgriddb.com/grid/4d13d13df1d5f05fb6f3f4d682d80b1a.png'
  },
  steamGame('Rise of the Tomb Raider', 391220),
  steamGame('Rust', 252490),
  steamGame('Dota 2', 570),
  steamGame('Lethal Company', 1966720),
  steamGame('No Man’s Sky', 275850),
  steamGame('Death Stranding', 1190460),
  steamGame('Control Ultimate Edition', 870780),
  steamGame('DOOM Eternal', 782330),
  steamGame('Hades', 1145360),
  steamGame('Hollow Knight', 367520),
  steamGame('Metro Exodus', 412020),
  steamGame('Assassin’s Creed Valhalla', 2208920),
  steamGame('The Last of Us Part I', 1888930),
  steamGame('Final Fantasy VII Remake', 1462040),
  steamGame('Bioshock Infinite', 8870),
];

const audioGames = [
  steamGame('Portal 2', 620),
  steamGame('Left 4 Dead 2', 550),
  steamGame('Terraria', 105600),
  steamGame('Stardew Valley', 413150),
  steamGame('Elden Ring', 1245620),
  steamGame('Baldur’s Gate 3', 1086940),
  steamGame('The Elder Scrolls V: Skyrim Special Edition', 489830),
  steamGame('Dark Souls III', 374320),
  steamGame('Borderlands 3', 397540),
  steamGame('Mass Effect Legendary Edition', 1328670),
  steamGame('Ori and the Will of the Wisps', 1057090),
  steamGame('Celeste', 504230),
  steamGame('Cuphead', 268910),
  steamGame('Slay the Spire', 646570),
  steamGame('Subnautica', 264710)
];
if (audioGames.length !== 15 ||
    audioGames.some((game) => games.some((app) => app.title === game.title))) {
  throw new Error('The audio screenshot catalogue must contain 15 titles not used by the Apps catalogue.');
}
// A seeded Fisher-Yates shuffle keeps the audio backdrop distinct and stable
// between runs, while leaving the general Apps catalogue in its original order.
let audioShuffleState = 0x6d6f6f6;
for (let index = audioGames.length - 1; index > 0; index--) {
  audioShuffleState = (Math.imul(audioShuffleState, 1664525) + 1013904223) >>> 0;
  const swapIndex = audioShuffleState % (index + 1);
  [audioGames[index], audioGames[swapIndex]] = [audioGames[swapIndex], audioGames[index]];
}

const gameplayImage =
  'https://i.ytimg.com/vi/7AoknT43HJQ/maxresdefault.jpg';
const streamMenuImage =
  'https://kotaku.com/app/uploads/2026/09/The-Legend-of-Zelda-40th-Anniversary-Direct-9.8.2026-42-52-screenshot.jpg';

const browser = await chromium.launch({ headless: true });
try {
  for (const name of (scenario === 'all' ? scenarios : [scenario])) {
    // Use the standard 1080p viewport for every scenario so Apps cards retain
    // the dimensions produced by the real catalogue CSS at a normal TV size.
    const viewport = { width: 1920, height: 1080 };
    const page = await browser.newPage({ viewport, deviceScaleFactor: 1 });
    page.setDefaultTimeout(20000);

    // Load the actual platform helper before any application script executes.
    // The WGT build places res/platform.js at the WebApp root as platform.js;
    // this source-tree harness must provide it explicitly. Resolve the same
    // immutable backend decision using a Tizen 6.0 capability fixture.
    await page.addInitScript(platformStartupScript);
    if (name === 'gamepad') {
      await page.addInitScript(() => {
        const buttons = Array.from({ length: 18 }, (_, index) => ({
          pressed: index === 0,
          touched: index === 0,
          value: index === 0 ? 1 : 0
        }));
        const playStationPad = {
          id: 'Sony Interactive Entertainment Wireless Controller',
          index: 0,
          connected: true,
          mapping: 'standard',
          axes: [0.65, 0.65, 0, 0],
          buttons,
          timestamp: 1,
          vibrationActuator: null
        };
        Object.defineProperty(navigator, 'getGamepads', {
          configurable: true,
          value: () => [playStationPad]
        });
      });
    }

    await page.goto(indexUrl, { waitUntil: 'networkidle' });
    await page.evaluate(({ theme, preserveStreamTransition }) => {
      document.body.dataset.colorTheme = preserveStreamTransition ? 'black-orange' : theme;
      document.documentElement.classList.remove('app-starting');
      document.documentElement.classList.add('normal-launch-background-ready');
      document.getElementById('html-launch-splash')?.remove();
      if (!preserveStreamTransition) document.getElementById('stream-transition-layer')?.remove();
      document.getElementById('settings-transition-overlay')?.remove();

      const mainLayer = document.getElementById('main-ui-layer');
      if (mainLayer) {
        mainLayer.classList.remove('ui-inactive');
        mainLayer.style.opacity = '1';
        mainLayer.style.display = '';
        mainLayer.setAttribute('aria-hidden', 'false');
      }
      const main = document.getElementById('main-content');
      if (main) {
        main.classList.remove('fullscreen');
        main.style.display = '';
        main.style.opacity = '1';
      }
      document.getElementById('background-layer')?.style.setProperty('display', 'none');
      document.getElementById('screensaver-overlay')?.style.setProperty('display', 'none');
      document.getElementById('popup-layer')?.style.setProperty('display', '');
      document.querySelectorAll('#popup-layer .mdl-tooltip').forEach((item) => {
        item.style.display = 'none';
      });
      document.getElementById('wasmSpinner')?.style.setProperty('display', 'none');
      document.getElementById('listener')?.style.setProperty('display', 'none');
      document.querySelectorAll('.ambient-wave-wrapper, .bubbles-background, .symbols-background')
        .forEach((element) => { element.style.display = 'none'; });

      // Keep the repository's own theme variables, typography, MDL controls,
      // spacing, shadows, borders and state styles. Only stop motion for stills.
      if (!preserveStreamTransition) {
        const freeze = document.createElement('style');
        freeze.id = 'screenshot-motion-freeze';
        freeze.textContent = '* , *::before, *::after { animation: none !important; transition: none !important; caret-color: transparent !important; }';
        document.head.appendChild(freeze);
      }
    }, { theme, preserveStreamTransition: name === 'stream-transition' });

    if (name === 'stream-transition') {
      await page.evaluate(() => {
        const mainLayer = document.getElementById('main-ui-layer');
        if (mainLayer) {
          mainLayer.style.display = 'none';
          mainLayer.setAttribute('aria-hidden', 'true');
        }
        const transitionLayer = document.getElementById('stream-transition-layer');
        if (!transitionLayer) throw new Error('The production stream-transition layer is unavailable.');
        const title = document.getElementById('loadingSpinnerTitle');
        const message = document.getElementById('loadingSpinnerMessage');
        if (!title || !message || typeof window.showStreamTransitionBackground !== 'function' ||
            typeof window.renderStreamEncryptionStatus !== 'function') {
          throw new Error('The production stream-transition hooks are unavailable.');
        }
        title.textContent = t('Starting') + ' Retrobat';
        message.textContent = t('Requesting stream from host...');
        window.renderStreamEncryptionStatus(3, ['streamEncryptionStatus']);
        window.showStreamTransitionBackground(null, false, false);

        // Freeze only the production progress bars at a deterministic 85% phase.
        // The primary bar reaches 85% at 50% of its 2s animation cycle, while
        // its leading glow is fully illuminated. Keep the starfield animated.
        const progressFreeze = document.createElement('style');
        progressFreeze.id = 'screenshot-stream-progress-freeze';
        progressFreeze.textContent = [
          '#loadingSpinner .loading-spinner-bar,',
          '#loadingSpinner .loading-spinner-bar::after {',
          '  -webkit-animation-delay: -1000ms !important;',
          '  animation-delay: -1000ms !important;',
          '  -webkit-animation-play-state: paused !important;',
          '  animation-play-state: paused !important;',
          '}'
        ].join(' ');
        document.head.appendChild(progressFreeze);
      });
      await page.waitForTimeout(1100);
    }
    if (name === 'settings') {
      await page.evaluate(() => {
        const main = document.getElementById('main-content');
        main.classList.add('settings-view-active');
        document.getElementById('hosts-carousel-viewport').style.display = 'none';
        document.getElementById('host-grid').style.display = 'none';
        document.getElementById('game-grid').style.display = 'none';

        const settings = document.getElementById('settings-list');
        settings.classList.remove('hide-container');
        settings.style.display = 'flex';
        settings.style.visibility = 'visible';

        document.querySelectorAll('.settings-options').forEach((item) => {
          item.style.display = 'none';
        });
        document.querySelectorAll('.settings-category').forEach((item) => {
          item.classList.remove('selected', 'hovered');
        });
        document.querySelector('.settings-category[data-category="interfaceSettings"]')
          ?.classList.add('selected');

        const pane = document.getElementById('interfaceSettings');
        pane.style.display = 'block';
        const rightPane = document.getElementById('settings-right-pane');
        rightPane.classList.remove('settings-pane-dimmed');
        rightPane.scrollTop = 0;

        document.getElementById('header-title').textContent = 'Settings';
        document.getElementById('main-header').style.display = '';
        document.getElementById('main-header').querySelectorAll('.mdl-layout__header-row > *')
          .forEach((item) => { item.style.display = ''; });
        ['settingsBtn', 'refreshHostsBtn', 'supportBtn', 'regenerateAppImagesBtn',
          'gamepadTestBtn', 'localAudioTestBtn'].forEach((id) => {
          const element = document.getElementById(id);
          if (element) element.style.display = 'none';
        });
        document.getElementById('restoreDefaultsBtn').style.display = '';
        document.getElementById('goBackBtn').style.display = '';

        // Keep Original applied (and checked), but place navigation focus on
        // Black & Orange without changing the active theme.
        if (typeof window.applyColorTheme === 'function') {
          window.applyColorTheme('original');
        }
        const themeSelector = document.getElementById('themeSelector');
        if (themeSelector) {
          if (typeof window.focusElement === 'function') {
            window.focusElement(themeSelector);
          } else {
            themeSelector.focus();
          }
          if (typeof window.setFocusedColorTheme === 'function') {
            window.setFocusedColorTheme('black-orange');
          }
        }
      });
    }

    if (name === 'gamepad') {
      const gamepadDiagnostics = await page.evaluate(() => {
        document.getElementById('settings-list').style.display = 'none';
        document.getElementById('game-grid').style.display = 'none';
        document.getElementById('main-header').style.display = '';
        // Match the Hosts header exactly: same DOM order, visibility and
        // hidden utility actions while the Gamepad Test dialog is open.
        ['settingsBtn', 'refreshHostsBtn', 'gamepadTestBtn',
          'localAudioTestBtn', 'supportBtn'].forEach((id) => {
          const button = document.getElementById(id);
          if (!button) throw new Error('Missing Hosts header button: ' + id);
          button.hidden = false;
          button.style.display = '';
        });
        ['regenerateAppImagesBtn', 'restoreDefaultsBtn'].forEach((id) => {
          const button = document.getElementById(id);
          if (!button) throw new Error('Missing hidden Hosts header button: ' + id);
          button.hidden = id === 'regenerateAppImagesBtn';
          button.style.display = 'none';
        });
        document.getElementById('game-grid').style.display = 'none';
        // The platform probe was initialized before application scripts ran,
        // so attachListeners() can safely complete the normal UI setup even
        // though this fixture bypasses the launch-splash completion callback.
        if (typeof window.attachListeners === 'function') {
          window.attachListeners();
        }

        const gamepadButton = document.getElementById('gamepadTestBtn');
        if (gamepadButton) {
          gamepadButton.hidden = false;
          gamepadButton.style.display = '';
          gamepadButton.click();
        }

        let gamepads = [];
        let gamepadReadError = null;
        try {
          gamepads = navigator.getGamepads ? Array.from(navigator.getGamepads()) : [];
        } catch (error) {
          gamepadReadError = String(error && error.message ? error.message : error);
        }
        const dialog = document.getElementById('gamepadTestDialog');
        const svg = dialog && dialog.querySelector('#gamepadTestSvg');
        const arrow = dialog && dialog.querySelector('#gamepadTestLeftStickArrow');
        const activeButton = dialog && dialog.querySelector('#gamepadTestA.gamepad-test-active');
        const state = window.gamepadTestDialogState;
        const arrowPath = arrow ? arrow.getAttribute('d') || '' : '';
        return {
          gamepadApi: typeof navigator.getGamepads,
          gamepadReadError,
          gamepads: gamepads.map((pad) => pad && ({
            id: pad.id,
            index: pad.index,
            connected: pad.connected,
            axes: Array.from(pad.axes || []),
            buttonCount: (pad.buttons || []).length,
            firstButtonPressed: !!(pad.buttons && pad.buttons[0] && pad.buttons[0].pressed)
          })),
          testButtonExists: !!gamepadButton,
          testButtonHidden: !!(gamepadButton && gamepadButton.hidden),
          attachListenersAvailable: typeof window.attachListeners === 'function',
          mainUiListenersAttached: window.mainUiListenersAttached === true,
          applicationBackend: window.MoonlightPlatformProbe.getApplicationBackend(),
          dialogExists: !!dialog,
          dialogOpen: !!(dialog && dialog.open),
          dialogVisible: !!(dialog && getComputedStyle(dialog).display !== 'none' &&
            getComputedStyle(dialog).visibility !== 'hidden'),
          svgExists: !!svg,
          svgLabel: svg ? svg.getAttribute('aria-label') : null,
          svgNamespace: svg ? svg.namespaceURI : null,
          activeFaceButton: !!activeButton,
          arrowExists: !!arrow,
          arrowOpacity: arrow ? arrow.getAttribute('opacity') : null,
          arrowPath,
          arrowPathHasLine: /L\s+\d/.test(arrowPath),
          state: state ? {
            controllerType: state.controllerType,
            gamepadIndex: state.gamepadIndex,
            axes: Array.from(state.axes || [])
          } : null
        };
      });

      const gamepadReady = gamepadDiagnostics.mainUiListenersAttached &&
        gamepadDiagnostics.dialogOpen &&
        gamepadDiagnostics.svgExists &&
        /PlayStation/.test(gamepadDiagnostics.svgLabel || '') &&
        gamepadDiagnostics.activeFaceButton &&
        gamepadDiagnostics.arrowOpacity === '1' &&
        gamepadDiagnostics.arrowPathHasLine;
      if (!gamepadReady) {
        throw new Error(
          'Gamepad screenshot setup failed; runtime diagnostics: ' +
          JSON.stringify(gamepadDiagnostics)
        );
      }
    }

    if (name === 'hosts') {
      await page.evaluate(() => {
        document.getElementById('settings-list').style.display = 'none';
        document.getElementById('game-grid').style.display = 'none';
        const viewport = document.getElementById('hosts-carousel-viewport');
        viewport.style.display = 'flex';
        viewport.style.visibility = 'visible';
        const clip = document.getElementById('hosts-carousel-clip');
        clip.style.display = 'flex';
        clip.style.flex = '0 0 auto';
        clip.style.height = '100%';
        const grid = document.getElementById('host-grid');
        const addHostCard = document.getElementById('addHostContainer');
        grid.replaceChildren();
        if (addHostCard) grid.appendChild(addHostCard);
        grid.classList.remove('host-grid-locked', 'host-grid-overflow-left', 'host-grid-overflow-right');
        grid.style.display = 'flex';
        grid.style.height = '100%';
        grid.style.justifyContent = 'flex-start';
        grid.style.alignItems = 'center';
        grid.style.transform = 'none';

        const hosts = [
          { uid: 'demo-online', name: 'Gaming PC · Living Room', state: 'connected' },
          { uid: 'demo-unpaired', name: 'Workstation · Office', state: 'unpaired' },
          { uid: 'demo-disconnected', name: 'Gaming Laptop', state: 'disconnected' },
          { uid: 'demo-online-2', name: 'Media Server', state: 'connected' }
        ];
        hosts.forEach((host) => {
          const card = document.createElement('div');
          card.id = 'host-container-' + host.uid;
          card.className = 'host-container mdl-card mdl-shadow--4dp';
          card.setAttribute('role', 'link');
          card.setAttribute('tabindex', '0');
          card.setAttribute('aria-label', host.name);
          if (host.uid === 'demo-online') card.classList.add('hovered');

          const cell = document.createElement('div');
          cell.id = 'host-' + host.uid;
          cell.className = 'mdl-card__title mdl-card--expand';
          const title = document.createElement('div');
          title.className = 'host-title mdl-card__title-text';
          const text = document.createElement('span');
          text.className = 'host-text disable-animation';
          text.textContent = host.name;
          title.appendChild(text);
          cell.appendChild(title);
          card.appendChild(cell);

          const menu = document.createElement('div');
          menu.id = 'hostMenuButton-' + host.uid;
          menu.className = 'host-menu';
          menu.setAttribute('aria-hidden', 'true');
          card.appendChild(menu);

          const icon = document.createElement('i');
          icon.id = 'host-status-' + host.uid;
          icon.className = 'material-symbols-outlined host-center-icon';
          if (host.state === 'connected') {
            icon.textContent = 'wifi';
            icon.classList.add('host-center-icon--connected');
          } else if (host.state === 'unpaired') {
            icon.textContent = 'lock';
            icon.classList.add('host-center-icon--unpaired');
          } else {
            icon.textContent = 'warning';
            icon.classList.add('host-center-icon--disconnected');
            card.classList.add('host-container-disconnected');
          }
          card.appendChild(icon);
          grid.appendChild(card);
        });

        // Reproduce updateHostsCarousel() after replacing the real host nodes.
        // The clip and track must have explicit measured widths: a percentage
        // width on the flex track leaves the clip with a zero intrinsic width.
        const cards = Array.from(grid.children);
        const firstCard = cards[0];
        const firstCardStyle = getComputedStyle(firstCard);
        const step = firstCard.offsetWidth +
          (parseFloat(firstCardStyle.marginLeft) || 0) +
          (parseFloat(firstCardStyle.marginRight) || 0);
        const viewportStyle = getComputedStyle(viewport);
        const horizontalPadding =
          (parseFloat(viewportStyle.paddingLeft) || 0) +
          (parseFloat(viewportStyle.paddingRight) || 0);
        const usableWidth = Math.max(0, viewport.clientWidth - horizontalPadding);
        const visibleCount = Math.min(4, Math.max(1, Math.floor(usableWidth / step)));
        const pageWidth = Math.min(cards.length, visibleCount) * step;
        clip.style.width = (pageWidth + 8) + 'px';
        grid.style.width = (cards.length * step) + 'px';
        grid.style.transform = 'translate3d(4px, 0, 0)';
        grid.dataset.carouselStart = '0';

        document.getElementById('header-title').textContent = 'Hosts';
        document.getElementById('main-header').style.display = '';
        ['settingsBtn', 'refreshHostsBtn', 'gamepadTestBtn',
          'localAudioTestBtn', 'supportBtn'].forEach((id) => {
          const button = document.getElementById(id);
          button.hidden = false;
          button.style.display = '';
        });
        ['regenerateAppImagesBtn', 'restoreDefaultsBtn'].forEach((id) => {
          const button = document.getElementById(id);
          button.hidden = id === 'regenerateAppImagesBtn';
          button.style.display = 'none';
        });
      });
    }

    if (name === 'apps' || name === 'audio') {
      await page.evaluate(({ games, showDialog }) => {
        document.getElementById('hosts-carousel-viewport').style.display = 'none';
        document.getElementById('host-grid').style.display = 'none';
        document.getElementById('settings-list').style.display = 'none';
        const grid = document.getElementById('game-grid');
        grid.replaceChildren();
        grid.style.display = 'flex';
        grid.style.visibility = 'visible';

        const visibleGames = showDialog ? games.slice(0, 15) : games;
        visibleGames.forEach((game, index) => {
          const card = document.createElement('div');
          card.id = 'game-container-' + (index + 1);
          card.className = 'game-container mdl-card mdl-shadow--4dp';
          card.setAttribute('role', 'link');
          card.setAttribute('tabindex', '0');
          card.setAttribute('aria-label', game.title);
          const cell = document.createElement('div');
          cell.id = 'game-' + (index + 1);
          cell.className = 'mdl-card__title mdl-card--expand';
          const title = document.createElement('div');
          title.className = 'game-title mdl-card__title-text';
          const text = document.createElement('span');
          text.className = 'game-text';
          text.textContent = game.title;
          if (game.title.length <= 20) text.classList.add('disable-animation');
          title.appendChild(text);
          cell.appendChild(title);
          card.appendChild(cell);

          const image = document.createElement('img');
          image.src = game.image;
          image.alt = '';
          image.className = 'fade-in';
          if (game.objectPosition) image.style.objectPosition = game.objectPosition;
          card.appendChild(image);
          grid.appendChild(card);
        });

        // Select the third card in the second rendered row, independent of
        // the number of columns produced by the production flex layout.
        const cards = Array.from(grid.querySelectorAll(':scope > .game-container'));
        const rowOffsets = Array.from(new Set(cards.map((card) => card.offsetTop))).sort((a, b) => a - b);
        const secondRowCards = rowOffsets.length >= 2
          ? cards.filter((card) => card.offsetTop === rowOffsets[1])
          : [];
        const selectedRunningCard = secondRowCards[2];
        if (selectedRunningCard) {
          selectedRunningCard.classList.add('current-game-active', 'hovered');
        }

        document.getElementById('header-title').textContent = 'Apps in Gaming PC · Living Room';
        document.getElementById('main-header').style.display = '';
        ['settingsBtn', 'refreshHostsBtn', 'supportBtn', 'restoreDefaultsBtn'].forEach((id) => {
          document.getElementById(id).style.display = 'none';
        });
        document.getElementById('regenerateAppImagesBtn').hidden = false;
        document.getElementById('regenerateAppImagesBtn').style.display = '';
        document.getElementById('gamepadTestBtn').hidden = false;
        document.getElementById('gamepadTestBtn').style.display = '';
        document.getElementById('localAudioTestBtn').hidden = false;
        document.getElementById('localAudioTestBtn').style.display = '';

        if (showDialog) {
          const overlay = document.getElementById('localAudioTestOverlay');
          const dialog = document.getElementById('localAudioTestDialog');
          overlay.style.display = 'flex';
          overlay.style.visibility = 'visible';
          const warning = document.getElementById('localAudioTestAudioWarning');
          warning.hidden = true;
          const info = document.getElementById('localAudioTestInfoPanel');
          info.hidden = true;
          const video = document.getElementById('localAudioTestVideo');
          video.pause();
          // The repository poster is the real local test media preview.
          if (typeof window.fadeInUiElement === 'function' && window.jQuery) {
            window.fadeInUiElement(window.jQuery(overlay), 'flex');
          }
          if (typeof window.showUiDialog === 'function') {
            window.showUiDialog(dialog);
          } else if (!dialog.open) {
            dialog.showModal();
          }
          document.getElementById('localAudioTestStop').disabled = true;
          const playButton = document.getElementById('localAudioTestPlay');
          // Match the production dialog's default navigation selection: Play is
          // the active control when the local sound-test dialog opens.
          if (typeof window.mark === 'function') window.mark(playButton);
          if (typeof window.focusElement === 'function') window.focusElement(playButton);
        }
      }, { games: name === 'audio' ? audioGames : (name === 'apps' ? games.slice(0, 18) : games), showDialog: name === 'audio' });
    }

    if (name === 'hosts' || name === 'apps' || name === 'audio' || name === 'gamepad') {
      const wavePhaseOffsets = { hosts: 0, apps: 1000, audio: 2000, gamepad: 3000 };
      const waveResult = await page.evaluate(async (phaseOffsetMs) => {
        const main = document.getElementById('main-content');
        const mainLayer = document.getElementById('main-ui-layer');
        if (!main || !mainLayer || !window.AmbientWavesWebGL) {
          return { started: false, reason: 'Waves renderer or main UI container unavailable' };
        }

        // Recreate the production ambient layer and use the exact Waves WebGL
        // renderer shipped with the application, not a screenshot-only drawing.
        const wrapper = document.createElement('div');
        wrapper.className = 'ambient-wave-wrapper';
        wrapper.setAttribute('aria-hidden', 'true');
        wrapper.style.display = 'block';
        main.insertBefore(wrapper, main.firstChild);
        mainLayer.dataset.ambientBackground = 'waves';
        mainLayer.classList.add('waves-active');

        const started = window.AmbientWavesWebGL.start(wrapper);
        if (!started) {
          wrapper.remove();
          mainLayer.classList.remove('waves-active');
          delete mainLayer.dataset.ambientBackground;
          return { started: false, reason: 'Waves WebGL renderer failed to start' };
        }

        // Give each scenario a deterministic position in the four-second Waves
        // cycle, then freeze the production renderer for a reproducible still.
        if (phaseOffsetMs > 0) {
          await new Promise((resolve) => setTimeout(resolve, phaseOffsetMs));
        }
        await new Promise((resolve) => requestAnimationFrame(resolve));
        window.AmbientWavesWebGL.pause();
        const canvas = wrapper.querySelector('canvas.ambient-wave-webgl');
        const rect = wrapper.getBoundingClientRect();
        return {
          started: !!canvas && canvas.width > 0 && canvas.height > 0 &&
            window.AmbientWavesWebGL.isActive(),
          width: canvas ? canvas.width : 0,
          height: canvas ? canvas.height : 0,
          wrapperHeight: rect.height
        };
      }, wavePhaseOffsets[name]);
      if (!waveResult.started) {
        throw new Error('Could not render the production Waves background: ' +
          (waveResult.reason || 'empty WebGL frame'));
      }
      console.log('Prepared static Waves background (' + waveResult.width + 'x' +
        waveResult.height + ')');
    }

    if (['hosts', 'apps', 'gamepad', 'audio'].includes(name)) {
      const summarySetup = await page.evaluate(() => {
        const preferences = {
          showConfigSummaryBar: 'bottom',
          resolution: '2560:1440',
          frameRate: '60',
          bitrate: '25',
          optimizeBitrate: false,
          hdrMode: true,
          videoCodec: 'AV1',
          ac3AudioMode: true,
          gameMode: true
        };
        const snapshot = {
          preferences,
          streamingEngine: 'EMSS',
          audioBackend: 'EMSS',
          audioConfig: '5.1',
          dolbyChannelLayout: 'Normal'
        };

        // Reuse the production summary renderer and its real DOM/CSS. These
        // readiness flags stand in for the completed startup preference load.
        window.configSummaryPreferenceLoaded = true;
        window.configSummaryValuesReady = true;
        window.configSummaryRevealReady = true;
        window.configSummaryTemporarilyHidden = false;
        window.configSummarySnapshot = snapshot;
        if (typeof window.updateConfigSummaryBar !== 'function') {
          throw new Error('The production configuration-summary renderer is unavailable.');
        }
        window.updateConfigSummaryBar(snapshot);

        const bar = document.getElementById('configSummaryBar');
        if (!bar) throw new Error('The production configuration-summary bar was not created.');
        bar.classList.add('config-summary-bottom');
        // Keep the production strip visible above the popup layer's dimming
        // backdrop in the Gamepad and Audio dialog screenshots.
        document.body.appendChild(bar);
        // Anchor the strip to the actual viewport edge, independently of the
        // surrounding page layout and the popup layer used by modal scenarios.
        bar.style.position = 'fixed';
        bar.style.top = 'auto';
        bar.style.right = '0';
        // Keep the entire production strip inside the screenshot viewport,
        // with its lower edge exactly aligned to the viewport's lower edge.
        bar.style.bottom = '0px';
        bar.style.left = '0';
        bar.style.width = '100%';
        bar.style.margin = '0';
        bar.style.zIndex = '41';
        bar.style.display = 'flex';

        return {
          exists: true,
          position: bar.classList.contains('config-summary-bottom') ? 'bottom' : 'other',
          display: getComputedStyle(bar).display,
          bottom: getComputedStyle(bar).bottom
        };
      });
      if (!summarySetup.exists || summarySetup.position !== 'bottom' ||
          summarySetup.display !== 'flex') {
        throw new Error('Could not prepare the production configuration summary bar: ' +
          JSON.stringify(summarySetup));
      }
    }

    if (name === 'stream') {
      await page.evaluate(({ gameplayImage }) => {
        document.getElementById('main-ui-layer').style.display = 'none';
        document.getElementById('stream-transition-layer')?.remove();
        const background = document.createElement('div');
        background.id = 'screenshot-gameplay-background';
        background.style.cssText =
          'position:fixed;inset:0;z-index:20;background:#080b12 url("' +
          gameplayImage + '") center center / cover no-repeat;';
        document.body.appendChild(background);

        const layer = document.getElementById('stream-diagnostics-layer');
        layer.style.display = 'block';
        layer.style.visibility = 'visible';
        layer.style.position = 'fixed';
        layer.style.inset = '0';
        layer.style.zIndex = '30';
        layer.style.pointerEvents = 'none';

        const stats = document.getElementById('performance-stats');
        stats.replaceChildren();
        stats.style.display = 'block';
        stats.style.width = 'max-content';
        stats.style.maxWidth = 'calc(100vw - 20px)';
        stats.style.background = 'rgba(0, 0, 0, 0.85)';

        // Mirror the production indicator definitions and order in messages.js.
        const pillDefinitions = [
          ['emss', 'EMSS'], ['wmp', 'WMP nat.'], ['h264', 'H264'], ['hevc', 'HEVC'],
          ['av1', 'AV1'], ['hdr', 'HDR'], ['opus', 'OPUS'], ['dd', 'DD'],
          ['ddplus', 'DD+'], ['pcm', 'PCM'], ['harddec', 'Hard dec.'], ['softdec', 'Soft dec.'],
          ['stereo', 'Stereo'], ['51', '5.1'], ['71', '7.1'], ['wifi', 'WiFi'],
          ['eth', 'Eth.'], ['game', 'Game']
        ];
        const activePills = new Set(['wmp', 'hevc', 'hdr', 'ddplus', 'harddec', '51', 'eth', 'game']);
        const pills = document.createElement('div');
        pills.className = 'performance-stats-pills';
        pills.setAttribute('aria-label', 'Stream feature indicators');
        pillDefinitions.forEach(([id, label]) => {
          const pill = document.createElement('span');
          pill.className = 'performance-stats-pill';
          pill.dataset.pill = id;
          pill.textContent = label;
          if (activePills.has(id)) pill.classList.add('is-active');
          pills.appendChild(pill);
        });
        // Keep every indicator on one line and size the panel to their full
        // intrinsic width, including the overlay's horizontal padding.
        pills.style.flexWrap = 'nowrap';
        pills.style.maxWidth = 'none';
        stats.appendChild(pills);
        const statsStyle = getComputedStyle(stats);
        const horizontalPadding =
          (parseFloat(statsStyle.paddingLeft) || 0) +
          (parseFloat(statsStyle.paddingRight) || 0);
        stats.style.width = (pills.scrollWidth + horizontalPadding) + 'px';

        const slowOpus = document.createElement('div');
        slowOpus.className = 'performance-stats-slow-opus';
        slowOpus.textContent = 'SLOW OPUS ACTIVE';
        slowOpus.style.display = 'none';
        stats.appendChild(slowOpus);

        const engine = document.createElement('div');
        engine.className = 'performance-stats-row performance-stats-engine';
        const engineLabel = document.createElement('span');
        engineLabel.className = 'performance-stats-label';
        engineLabel.textContent = 'Motor:';
        const engineValue = document.createElement('span');
        engineValue.className = 'performance-stats-value';
        // Mirror updatePerformanceStatsTvCpu() in messages.js.
        engineValue.textContent = 'Native [CPU: 27%]';
        engine.append(engineLabel, engineValue);
        stats.appendChild(engine);

        const text = document.createElement('div');
        text.className = 'performance-stats-text';
        const rowData = [
          ['videoStream', 'Video stream:', '2560x1440 (Codec: HEVC Main 10 L5.0)', 'video'],
          ['audioStream', 'Audio stream:', 'E-AC-3', 'audio'],
          ['videoFps', 'Video FPS:', '60.00', 'other'],
          ['audioBitrate', 'Audio bitrate:', '768 kbps', 'other'],
          ['audioFec', 'Audio FEC:', '0 recovered · 0 failed · 0 out-of-order', 'fec'],
          ['frameRates', 'Frame rates:', '60.00 Recv | 60.00 Dec | 60.00 Accepted', 'other'],
          ['incomingBitrate', 'Incoming bitrate from network:', '48.00 Mbps', 'other'],
          ['framesMissing', 'Frames missing from stream:', '0.00%', 'other'],
          ['networkLatency', 'Average network latency:', '3 ms (variance: 2 ms)', 'other'],
          ['decodingTime', 'Average processing time:', '2.10 ms', 'other'],
          ['frameQueueDelay', 'Average frame queue delay:', '1.40 ms', 'other'],
          ['rendererSubmitTime', 'Average renderer submit time:', '0.60 ms', 'other'],
          ['captureTiming', 'Host-client latency:', '1.20 ms', 'other']
        ];
        rowData.forEach(([id, label, value, kind]) => {
          const separator = document.createElement('div');
          separator.className = 'performance-stats-separator';
          separator.setAttribute('aria-hidden', 'true');
          separator.style.display = id === 'framesMissing' ? '' : 'none';
          text.appendChild(separator);

          const row = document.createElement('div');
          row.className = 'performance-stats-row';
          row.dataset.row = id;
          if (kind === 'fec') row.classList.add('performance-stats-audio-fec', 'performance-stats-audio-fec--normal');

          const labelNode = document.createElement('span');
          labelNode.className = 'performance-stats-label';
          labelNode.textContent = label;
          const valueNode = document.createElement('span');
          valueNode.className = 'performance-stats-value';

          if (kind === 'video') {
            valueNode.appendChild(document.createTextNode(value + ' '));
            const hdr = document.createElement('span');
            hdr.className = 'performance-stats-hdr-rainbow';
            hdr.textContent = 'HDR';
            valueNode.appendChild(hdr);
          } else if (kind === 'audio') {
            valueNode.appendChild(document.createTextNode(value + ' '));
            const mode = document.createElement('span');
            mode.className = 'performance-stats-audio-mode-group';
            mode.appendChild(document.createTextNode('['));
            const icon = document.createElement('i');
            icon.className = 'material-icons performance-stats-audio-mode-icon performance-stats-audio-mode-icon--hardware';
            icon.setAttribute('aria-hidden', 'true');
            icon.textContent = 'check_circle';
            mode.appendChild(icon);
            mode.appendChild(document.createTextNode(' Hardware] (5.1, 6 channels)'));
            valueNode.appendChild(mode);
          } else {
            valueNode.textContent = value;
          }
          row.append(labelNode, valueNode);
          text.appendChild(row);
        });
        stats.appendChild(text);

        function makeGraph(id, type, ariaLabel, height) {
          const canvas = document.createElement('canvas');
          canvas.id = id;
          canvas.setAttribute('role', 'img');
          canvas.setAttribute('aria-label', ariaLabel);
          const width = 520;
          canvas.width = width;
          canvas.height = height;
          canvas.style.display = 'block';
          canvas.style.width = '0px';
          canvas.style.minWidth = '100%';
          canvas.style.height = height + 'px';
          canvas.style.marginTop = '16px';
          const ctx = canvas.getContext('2d');
          if (!ctx) return canvas;

          const white = 'rgba(255,255,255,0.95)';
          const softWhite = 'rgba(255,255,255,0.85)';
          const grid = 'rgba(255,255,255,0.20)';
          const left = 34;
          const right = width - 4;
          const plotWidth = right - left;
          ctx.clearRect(0, 0, width, height);
          ctx.textBaseline = 'middle';
          ctx.textAlign = 'left';
          ctx.font = '12px sans-serif';
          ctx.fillStyle = white;

          if (type === 'network') {
            const title = 'Network latency (RTT, ms)';
            ctx.fillText(title, 4, 9);
            const legend = [
              { color: '#35c879', label: '<5' },
              { color: '#f2cc45', label: '5–9' },
              { color: '#ff9638', label: '10–19' },
              { color: '#ff4d4f', label: '20+ !' }
            ];
            let legendX = 4 + ctx.measureText(title).width + 14;
            legend.forEach((item) => {
              ctx.fillStyle = item.color;
              ctx.fillRect(legendX, 5, 8, 8);
              ctx.fillStyle = 'rgba(255,255,255,0.92)';
              ctx.fillText(item.label, legendX + 12, 9);
              legendX += 22 + ctx.measureText(item.label).width;
            });
            ctx.fillStyle = 'rgba(255,255,255,0.92)';
            ctx.fillText('|', legendX + 2, 9);
            legendX += ctx.measureText('|').width + 16;
            [
              { color: '#f2cc45', label: 'FEC recovery' },
              { color: '#ff4d4f', label: 'FEC error' }
            ].forEach((item) => {
              ctx.beginPath();
              ctx.fillStyle = item.color;
              ctx.arc(legendX + 3, 9, 3, 0, Math.PI * 2);
              ctx.fill();
              ctx.fillStyle = 'rgba(255,255,255,0.92)';
              ctx.fillText(item.label, legendX + 10, 9);
              legendX += 22 + ctx.measureText(item.label).width;
            });

            const top = 35;
            const bottom = 138;
            const plotHeight = bottom - top;
            const scaleMaximum = 30;
            ctx.font = '10px sans-serif';
            ctx.fillStyle = softWhite;
            ctx.save();
            ctx.textAlign = 'right';
            ctx.fillText(String(scaleMaximum), 30, top);
            ctx.fillText(String(scaleMaximum / 2), 30, top + plotHeight / 2);
            ctx.fillText('0', 30, bottom);
            ctx.restore();
            ctx.strokeStyle = grid;
            ctx.lineWidth = 1;
            [top + 0.5, top + plotHeight / 2 + 0.5, bottom + 0.5].forEach((y) => {
              ctx.beginPath();
              ctx.moveTo(left, y);
              ctx.lineTo(right, y);
              ctx.stroke();
            });

            let networkSeed = 0x4d4c5354;
            const networkNoise = () => {
              networkSeed = (Math.imul(networkSeed, 1664525) + 1013904223) >>> 0;
              return networkSeed / 0x100000000;
            };
            const samples = Array.from({ length: 60 }, (_, index) => {
              // Normal RTT bars stay close in height, with irregular isolated spikes.
              const redSamples = [18, 47];
              const amberSamples = [7, 24, 41, 56];
              const ordinary = 2.1 + networkNoise() * 2.1;
              const value = redSamples.includes(index) ? (index === 18 ? 23 : 26) :
                amberSamples.includes(index) ? 5.8 + networkNoise() * 2.2 : ordinary;
              return {
                rtt: Math.min(29, value),
                droppedFrames: index % 23 === 0 ? 1 : 0,
                audioFecRecovered: index % 19 === 0 ? 1 : 0,
                audioFecFailed: index === 46 ? 1 : 0
              };
            });
            const slotWidth = plotWidth / 60;
            const barWidth = Math.max(1, Math.floor(slotWidth * 0.72));
            samples.forEach((sample, index) => {
              const rtt = Math.max(0, Math.min(scaleMaximum, sample.rtt));
              let barHeight = sample.rtt > 0 ? Math.max(2, rtt / scaleMaximum * plotHeight) : 2;
              if (sample.droppedFrames > 0) barHeight = Math.max(4, barHeight);
              const x = left + index * slotWidth + (slotWidth - barWidth) / 2;
              const color = sample.rtt >= 20 ? '#ff4d4f' :
                sample.rtt >= 10 ? '#ff9638' :
                sample.rtt >= 5 ? '#f2cc45' :
                sample.rtt <= 0 ? '#858b96' : '#35c879';
              ctx.fillStyle = color;
              ctx.fillRect(Math.round(x), Math.round(bottom - barHeight), barWidth, Math.ceil(barHeight));
              if (sample.audioFecRecovered > 0 || sample.audioFecFailed > 0) {
                ctx.beginPath();
                ctx.fillStyle = sample.audioFecFailed > 0 ? '#ff4d4f' : '#f2cc45';
                ctx.arc(left + (index + 0.5) * slotWidth, 149, 3, 0, Math.PI * 2);
                ctx.fill();
              }
            });
          } else if (type === 'host') {
            const title = 'Host processing latency (ms)';
            ctx.fillText(title, 4, 9);
            // Keep the normal traces almost flat and tightly grouped. Three
            // consecutive samples model a brief maximum-latency excursion.
            const hostNoise = (index) => {
              let value = Math.imul(index + 1, 1664525) + 1013904223;
              value >>>= 0;
              value = Math.imul(value ^ (value >>> 15), 2246822519) >>> 0;
              return (value ^ (value >>> 13)) / 0x100000000;
            };
            const hostSamples = Array.from({ length: 60 }, (_, index) => {
              const baseline = 1.45 + Math.sin(index / 10) * 0.09 +
                Math.sin(index / 23) * 0.05 + hostNoise(index) * 0.05;
              const maximumExcursion = [
                3.8, 4.7, 5.6, 5.1, 4.3, 3.2
              ][index - 24] || 0;
              const minimumDip = index >= 42 && index <= 44 ? 1.2 : 0;
              const minimum = baseline - minimumDip;
              const average = baseline + 0.10;
              const maximum = baseline + 0.22 + maximumExcursion;
              return { minimum, maximum, average };
            });
            const series = [
              { label: 'Host latency minimum', color: '#4fc3f7', values: 'minimum' },
              { label: 'Host latency maximum', color: '#ff7043', values: 'maximum' },
              { label: 'Host latency average', color: '#c084fc', values: 'average' }
            ];
            let legendX = 4 + ctx.measureText(title).width + 14;
            series.forEach((item) => {
              ctx.fillStyle = item.color;
              ctx.fillRect(legendX, 5, 8, 8);
              ctx.fillStyle = 'rgba(255,255,255,0.92)';
              ctx.fillText(item.label, legendX + 12, 9);
              legendX += 22 + ctx.measureText(item.label).width;
            });
            const top = 35;
            const bottom = 149;
            const plotHeight = bottom - top;
            const scaleMaximum = 10;
            ctx.font = '10px sans-serif';
            ctx.fillStyle = softWhite;
            ctx.save();
            ctx.textAlign = 'right';
            ctx.fillText(String(scaleMaximum), 30, top);
            ctx.fillText(String(scaleMaximum / 2), 30, top + plotHeight / 2);
            ctx.fillText('0', 30, bottom);
            ctx.restore();
            ctx.strokeStyle = grid;
            ctx.lineWidth = 1;
            [top + 0.5, top + plotHeight / 2 + 0.5, bottom + 0.5].forEach((y) => {
              ctx.beginPath();
              ctx.moveTo(left, y);
              ctx.lineTo(right, y);
              ctx.stroke();
            });
            series.forEach((item, seriesIndex) => {
              ctx.beginPath();
              ctx.strokeStyle = item.color;
              ctx.lineWidth = 2;
              let hasPrevious = false;
              for (let index = 0; index < 60; index++) {
                const value = hostSamples[index][item.values];
                const x = left + (index + 0.5) * (plotWidth / 60);
                const y = bottom - (Math.max(0, Math.min(scaleMaximum, value)) / scaleMaximum) * plotHeight;
                if (hasPrevious) ctx.lineTo(x, y);
                else ctx.moveTo(x, y);
                hasPrevious = true;
              }
              ctx.stroke();
            });
          } else if (type === 'capture') {
            ctx.fillText('Host-client latency', 4, 9);
            const top = 24;
            const bottom = 69;
            const plotHeight = bottom - top;
            const scaleMaximum = 5;
            ctx.font = '10px sans-serif';
            ctx.fillStyle = softWhite;
            ctx.save();
            ctx.textAlign = 'right';
            ctx.fillText(String(scaleMaximum), 30, top);
            ctx.fillText(String(Math.round(scaleMaximum / 2)), 30, top + plotHeight / 2);
            ctx.fillText('0', 30, bottom);
            ctx.restore();
            ctx.strokeStyle = 'rgba(53,200,121,0.20)';
            ctx.lineWidth = 1;
            [0, 0.25, 0.5, 0.75, 1].forEach((fraction) => {
              const y = top + plotHeight * fraction + 0.5;
              ctx.beginPath();
              ctx.moveTo(left, y);
              ctx.lineTo(right, y);
              ctx.stroke();
            });
            ctx.beginPath();
            ctx.strokeStyle = '#35c879';
            ctx.lineWidth = 2;
            ctx.lineJoin = 'round';
            ctx.lineCap = 'round';
            let previousX = 0;
            let previousY = 0;
            for (let index = 0; index < 60; index++) {
              const value = 1.1 + Math.sin(index / 6) * 0.22 + Math.cos(index / 11) * 0.12;
              const x = left + (index + 0.5) * (plotWidth / 60);
              const y = bottom - (Math.max(0, Math.min(scaleMaximum, value)) / scaleMaximum) * plotHeight;
              if (index === 0) ctx.moveTo(x, y);
              else {
                const midpointX = (previousX + x) / 2;
                const midpointY = (previousY + y) / 2;
                ctx.quadraticCurveTo(previousX, previousY, midpointX, midpointY);
              }
              previousX = x;
              previousY = y;
            }
            ctx.lineTo(previousX, previousY);
            ctx.stroke();
          }
          return canvas;
        }

        function makeGauge(id, label, value) {
          const item = document.createElement('div');
          item.className = 'performance-stats-hardware-gauge';
          item.dataset.metric = id;
          const canvas = document.createElement('canvas');
          canvas.className = 'performance-stats-hardware-gauge-canvas';
          canvas.width = 96;
          canvas.height = 56;
          canvas.setAttribute('role', 'img');
          canvas.setAttribute('aria-label', label);
          const number = document.createElement('div');
          number.className = 'performance-stats-hardware-gauge-value';
          number.textContent = value + '%';
          const caption = document.createElement('div');
          caption.className = 'performance-stats-hardware-gauge-label';
          caption.textContent = label;
          item.append(canvas, number, caption);
          const ctx = canvas.getContext('2d');
          if (ctx) {
            const percent = Math.max(0, Math.min(100, value));
            const color = percent >= 90 ? '#ff4d4f' : percent >= 70 ? '#f2cc45' : '#35c879';
            ctx.lineWidth = 14;
            ctx.lineCap = 'butt';
            ctx.strokeStyle = 'rgba(255,255,255,0.16)';
            ctx.beginPath(); ctx.arc(48, 47, 34, Math.PI, Math.PI * 2, false); ctx.stroke();
            if (percent > 0) {
              ctx.strokeStyle = color;
              ctx.beginPath();
              ctx.arc(48, 47, 34, Math.PI, Math.PI + Math.PI * percent / 100, false);
              ctx.stroke();
            }
          }
          return item;
        }

        // Match the production DOM order: capture-timing graph, host gauges,
        // network graph, host-processing graph, then encryption status.
        const captureGraph = makeGraph(
          'performance-stats-capture-graph', 'capture', 'Host-client latency', 80
        );
        stats.appendChild(captureGraph);

        const hardware = document.createElement('div');
        hardware.id = 'performance-stats-hardware-metrics';
        hardware.className = 'performance-stats-hardware-metrics';
        const hardwareTitle = document.createElement('div');
        hardwareTitle.className = 'performance-stats-hardware-metrics-title';
        hardwareTitle.textContent = 'Current host usage status - AMD Radeon RX 9070 XT (67º)';
        const gauges = document.createElement('div');
        gauges.className = 'performance-stats-hardware-gauges';
        gauges.append(
          makeGauge('cpu', 'CPU Usage', 38),
          makeGauge('gpu', 'GPU Usage', 72),
          makeGauge('encoder', 'Encoder usage', 24),
          makeGauge('vram', 'VRAM Usage', 61)
        );
        hardware.append(hardwareTitle, gauges);
        stats.appendChild(hardware);

        stats.appendChild(makeGraph(
          'performance-stats-graph', 'network', 'Network latency (RTT, ms)', 160
        ));
        stats.appendChild(makeGraph(
          'performance-stats-host-graph', 'host', 'Host processing latency (ms)', 160
        ));

        const encryptionSlot = document.createElement('div');
        encryptionSlot.className = 'performance-stats-encryption-slot';
        encryptionSlot.style.height = 'auto';
        encryptionSlot.style.minHeight = '24px';
        encryptionSlot.style.marginTop = '8px';
        encryptionSlot.style.overflow = 'visible';
        encryptionSlot.style.display = 'flex';
        encryptionSlot.style.alignItems = 'center';
        encryptionSlot.style.justifyContent = 'center';
        const encryption = document.createElement('div');
        encryption.id = 'performanceStatsEncryptionStatus';
        encryption.className = 'stream-encryption-status performance-stats-encryption-status';
        encryption.setAttribute('aria-live', 'polite');
        const lock = document.createElement('i');
        lock.id = 'performanceStatsEncryptionIcon';
        lock.className = 'stream-encryption-icon material-icons';
        lock.setAttribute('aria-hidden', 'true');
        lock.textContent = 'lock';
        const encryptionText = document.createElement('span');
        encryptionText.id = 'performanceStatsEncryptionMessage';
        encryptionText.textContent = 'Encrypted connection';
        encryption.append(lock, encryptionText);
        encryptionSlot.appendChild(encryption);
        stats.appendChild(encryptionSlot);
        if (typeof window.renderStreamEncryptionStatus !== 'function') {
          throw new Error('The production stream-encryption status renderer is unavailable.');
        }
        // Reuse the production encrypted state and visual classes, then place
        // its fixed-position indicator in the statistics panel footer.
        window.renderStreamEncryptionStatus(3, ['performanceStatsEncryptionStatus']);
        encryption.style.display = 'flex';
        encryption.style.position = 'static';
        encryption.style.left = 'auto';
        encryption.style.bottom = 'auto';
        encryption.style.transform = 'none';
        encryption.style.width = 'auto';
        encryption.style.maxWidth = 'none';
        encryption.style.zIndex = 'auto';
      }, { gameplayImage });
    }


    if (name === 'stream-menu') {
      await page.evaluate(({ streamMenuImage }) => {
        document.getElementById('main-ui-layer').style.display = 'none';
        document.getElementById('stream-transition-layer')?.remove();
        const diagnostics = document.getElementById('stream-diagnostics-layer');
        if (diagnostics) diagnostics.style.display = 'none';

        // A still image stands in for the live video plane. The actual stream
        // menu is opened below through toggleStreamMenuDialog(), not recreated.
        const video = document.createElement('img');
        video.id = 'screenshot-stream-menu-video';
        video.src = streamMenuImage;
        video.alt = '';
        video.draggable = false;
        video.style.cssText =
          'position:fixed;inset:0;z-index:20;width:100vw;height:100vh;object-fit:cover;';
        document.body.appendChild(video);

        // Model the confirmed ESPlusPlayer session state consumed by the real
        // stream-menu readiness checks. No player or host connection is started.
        window._streamingEngineState = {
          selected: 'ESPLUSPLAYER',
          active: 'ESPLUSPLAYER',
          confirmed: true,
          videoReady: true
        };
        window._activeStreamingEngine = 'ESPLUSPLAYER';
        window._activeStreamingEngineConfirmed = true;
        window._streamConnectionEstablished = true;
        window._streamTransitionHiddenForSession = true;
        window._normalStreamVideoReady = true;
        window._directSmartHubVideoReady = false;
        window.isInGame = true;
        window.moonlightVideoWindowOverlay = null;

        // Report multichannel input without reporting FFmpeg upmix availability.
        // Production therefore inserts the real control in its normal position,
        // with the native disabled state and no backend request path available.
        if (typeof window.updateCachedSurroundUpmixStatus === 'function') {
          window.updateCachedSurroundUpmixStatus(1);
        } else {
          throw new Error('The production surround-upmix status hook is unavailable.');
        }

        // The menu's native input-blocking hook is inert in this screenshot-only
        // session; all menu construction, navigation and styling remain real.
        window.ESPlusPlayerTransport = window.ESPlusPlayerTransport || {};
        window.ESPlusPlayerTransport.setStreamMenuInputBlocked = function() {};

        if (typeof window.toggleStreamMenuDialog !== 'function') {
          throw new Error('The production stream-menu entry point is unavailable.');
        }
        window.toggleStreamMenuDialog();
      }, { streamMenuImage });

      await page.waitForFunction(() => {
        const dialog = document.getElementById('streamMenuDialog');
        return !!dialog && dialog.open &&
          dialog.querySelectorAll('button.stream-menu-option').length >= 10;
      });

      // Let the production Navigation.enter() focus timer finish before
      // moving the screenshot's selected item to the stats option.
      await page.waitForTimeout(150);
      await page.evaluate(() => {
        const dialog = document.getElementById('streamMenuDialog');
        const target = document.getElementById('streamMenuToggleStats');
        const items = Array.from(dialog.querySelectorAll('button'));
        const targetIndex = items.indexOf(target);
        if (!target || targetIndex < 0) {
          throw new Error('The production Show performance stats option was not created.');
        }
        if (typeof Views !== 'undefined' && Views.StreamMenuDialog) {
          Views.StreamMenuDialog.view.index = targetIndex;
        }
        dialog.querySelectorAll('.hovered').forEach((item) => item.classList.remove('hovered'));
        target.classList.add('hovered');
        if (typeof window.focusElement === 'function') {
          window.focusElement(target);
        } else {
          target.focus();
        }
      });
    }

    // Wait for fonts, then decode every cover/poster and background image.
    await page.evaluate(() => document.fonts.ready);
    const imageStatus = await page.evaluate(async () => {
      const images = Array.from(document.images);
      return Promise.all(images.map(async (image) => {
        try {
          await image.decode();
          return { src: image.currentSrc || image.src, loaded: image.naturalWidth > 0 };
        } catch {
          return { src: image.currentSrc || image.src, loaded: false };
        }
      }));
    });
    const failed = imageStatus.filter((item) => !item.loaded);
    if (failed.length) {
      console.warn('[' + name + '] ' + failed.length + ' image(s) did not load:');
      failed.forEach((item) => console.warn('  ' + item.src));
    }
    if (name === 'stream') {
      const gameplayImageStatus = await page.evaluate(async (url) => {
        const image = new Image();
        image.src = url;
        try {
          await image.decode();
          return { decoded: true, width: image.naturalWidth };
        } catch {
          return { decoded: false, width: 0 };
        }
      }, gameplayImage);
      if (!gameplayImageStatus.decoded) {
        throw new Error('Could not decode the gameplay background image: ' + gameplayImage);
      }
      if (gameplayImageStatus.width < 1280) {
        throw new Error(
          'Gameplay background image is too narrow (' + gameplayImageStatus.width +
          'px; minimum 1280px): ' + gameplayImage
        );
      }
      await page.waitForFunction(() => {
        const el = document.getElementById('screenshot-gameplay-background');
        return !!el && getComputedStyle(el).backgroundImage !== 'none';
      });
    }


    if (name === 'stream-menu') {
      const streamMenuImageStatus = await page.evaluate(async (url) => {
        const image = new Image();
        image.src = url;
        try {
          await image.decode();
          return { decoded: true, width: image.naturalWidth, height: image.naturalHeight };
        } catch {
          return { decoded: false, width: 0, height: 0 };
        }
      }, streamMenuImage);
      if (!streamMenuImageStatus.decoded || streamMenuImageStatus.width < 960) {
        throw new Error(
          'Could not decode a suitable stream-menu video background (' +
          streamMenuImageStatus.width + 'x' + streamMenuImageStatus.height + '): ' +
          streamMenuImage
        );
      }
    }

    if (name === 'hosts' || name === 'gamepad') {
      // Reassert the Hosts header after application startup and dialog setup.
      await page.evaluate(() => {
        const header = document.getElementById('main-header');
        const row = header && header.querySelector('.mdl-layout__header-row');
        const navigation = header && header.querySelector('.mdl-navigation');
        if (!header || !row || !navigation) throw new Error('Hosts header structure is incomplete.');
        header.style.display = '';
        row.style.display = 'flex';
        navigation.style.display = 'flex';
        ['settingsBtn', 'refreshHostsBtn', 'gamepadTestBtn', 'localAudioTestBtn', 'supportBtn'].forEach((id) => {
          const button = document.getElementById(id);
          if (!button) throw new Error('Missing Hosts header button: ' + id);
          button.hidden = false;
          button.style.display = 'inline-flex';
          button.style.visibility = 'visible';
        });
        ['regenerateAppImagesBtn', 'restoreDefaultsBtn'].forEach((id) => {
          const button = document.getElementById(id);
          if (!button) throw new Error('Missing hidden Hosts header button: ' + id);
          button.hidden = true;
          button.style.display = 'none';
        });
      });
    }

    // Wait until screenshot-relevant resources and layout have settled. This is
    // deliberately harness-only: production CSS and application code are untouched.
    await page.evaluate(async () => {
      if (document.fonts && document.fonts.ready) {
        await document.fonts.ready;
      }

      const images = Array.from(document.images);
      await Promise.all(images.map((image) => {
        if (image.complete) return Promise.resolve();
        return new Promise((resolve) => {
          image.addEventListener('load', resolve, { once: true });
          image.addEventListener('error', resolve, { once: true });
        });
      }));

      const selectors = [
        'html',
        'body',
        '#main-content',
        '#game-grid',
        '#configSummaryBar',
        '#main-header',
        '.ambient-wave-wrapper'
      ];
      const sample = () => {
        const elements = selectors.flatMap((selector) =>
          Array.from(document.querySelectorAll(selector)));
        elements.push(...document.querySelectorAll(
          '#game-grid > .game-container, #host-grid > .host-container'
        ));
        return JSON.stringify({
          scrollX: window.scrollX,
          scrollY: window.scrollY,
          elements: elements.map((element) => {
            const rect = element.getBoundingClientRect();
            return [
              element.id || element.className || element.tagName,
              rect.x, rect.y, rect.width, rect.height,
              element.scrollTop, element.scrollLeft,
              element.scrollHeight, element.scrollWidth
            ].map((value) => typeof value === 'number'
              ? Math.round(value * 100) / 100 : value);
          })
        });
      };

      let previous = null;
      let stableFrames = 0;
      for (let frame = 0; frame < 180; frame++) {
        await new Promise((resolve) => requestAnimationFrame(resolve));
        const current = sample();
        if (current === previous) {
          stableFrames++;
          if (stableFrames >= 6) return;
        } else {
          previous = current;
          stableFrames = 0;
        }
      }
      throw new Error(
        'Screenshot layout did not remain stable for six consecutive animation frames. ' +
        'Final geometry: ' + sample()
      );
    });

    // Apply the final header state only after application startup and layout
    // have settled, so late UI initialization cannot undo the screenshot fixture.
    if (['hosts', 'gamepad', 'apps', 'audio'].includes(name)) {
      await page.evaluate((name) => {
        const goBack = document.getElementById('goBackBtn');
        const gamepad = document.getElementById('gamepadTestBtn');
        if (!goBack || !gamepad) {
          throw new Error('Required screenshot header controls are missing.');
        }
        if (name === 'hosts' || name === 'gamepad') {
          goBack.hidden = true;
          goBack.style.display = 'none';
        } else {
          gamepad.hidden = false;
          gamepad.removeAttribute('hidden');
          gamepad.style.removeProperty('display');
          gamepad.style.visibility = 'visible';
        }
      }, name);
    }

    const validation = await page.evaluate((name) => {
      const summaryRequired = ['hosts', 'apps', 'gamepad', 'audio'].includes(name);
      const summaryBar = document.getElementById('configSummaryBar');
      const summaryRect = summaryBar && summaryBar.getBoundingClientRect();
      const summaryValues = {
        engine: document.getElementById('summaryPlaybackEngine')?.textContent.trim(),
        resolution: document.getElementById('summaryResolution')?.textContent.trim(),
        bitrate: document.getElementById('summaryBitrate')?.textContent.trim(),
        hdr: document.getElementById('summaryHdr')?.textContent.trim(),
        codec: document.getElementById('summaryCodec')?.textContent.trim(),
        audio: document.getElementById('summaryAudio')?.textContent.trim(),
        dolby: document.querySelector('#summaryDolby .config-summary-toggle-text')?.textContent.trim(),
        gameMode: document.getElementById('summaryGameMode')?.textContent.trim(),
        gameModeLabel: document.querySelector('[data-summary-id="summaryGameMode"] .config-summary-label')?.textContent.trim(),
        gameModeLabelKey: document.querySelector('[data-summary-id="summaryGameMode"] .config-summary-label')?.getAttribute('data-i18n')
      };
      const summaryBarValid = !summaryRequired || (
        !!summaryBar && getComputedStyle(summaryBar).display === 'flex' &&
        summaryBar.classList.contains('config-summary-bottom') &&
        !!summaryRect && summaryRect.height > 0 &&
        getComputedStyle(summaryBar).position === 'fixed' &&
        summaryRect.top >= -0.5 &&
        summaryRect.bottom <= innerHeight + 0.5 &&
        Math.abs(summaryRect.bottom - innerHeight) <= 0.5 &&
        Math.abs(summaryRect.left) <= 0.5 &&
        Math.abs(summaryRect.right - innerWidth) <= 0.5 &&
        summaryValues.engine === 'EMSS' &&
        summaryValues.resolution === '2560x1440 (QHD)' &&
        summaryValues.bitrate === '25 Mbps' &&
        summaryValues.hdr === 'on' &&
        summaryValues.codec === 'AV1' &&
        summaryValues.audio === '5.1' &&
        summaryValues.dolby === 'on' &&
        summaryValues.gameMode === 'on' &&
        summaryValues.gameModeLabelKey === 'Game mode' &&
        summaryValues.gameModeLabel !== 'Game mode summary'
      );
      const summaryDetail = summaryRequired
        ? '; bottom configuration summary ' + (summaryBarValid
          ? 'edge-aligned with 2K/HDR/Dolby/Game Mode/5.1/AV1/EMSS/25 Mbps'
          : 'missing or incorrect (' + JSON.stringify(summaryValues) + ')')
        : '';
      const visible = (element) => {
        if (!element) return false;
        const rect = element.getBoundingClientRect();
        const style = getComputedStyle(element);
        return style.display !== 'none' && style.visibility !== 'hidden' &&
          rect.width > 0 && rect.height > 0;
      };
      if (name === 'stream-transition') {
        const layer = document.getElementById('stream-transition-layer');
        const canvas = document.getElementById('stream-transition-frame');
        const spinner = document.getElementById('loadingSpinner');
        const primaryBar = spinner && spinner.querySelector('.loading-spinner-bar--primary');
        const title = document.getElementById('loadingSpinnerTitle');
        const message = document.getElementById('loadingSpinnerMessage');
        const encryption = document.getElementById('streamEncryptionStatus');
        const encryptionIcon = document.getElementById('streamEncryptionIcon');
        const encryptionMessage = document.getElementById('streamEncryptionMessage');
        const track = spinner && spinner.querySelector('.loading-spinner-track');
        const trackRect = track && track.getBoundingClientRect();
        const primaryRect = primaryBar && primaryBar.getBoundingClientRect();
        const progressRatio = trackRect && trackRect.width > 0
          ? primaryRect.width / trackRect.width : 0;
        const primaryStyle = primaryBar && getComputedStyle(primaryBar);
        const glowStyle = primaryBar && getComputedStyle(primaryBar, '::after');
        const progressFrozen = !!primaryStyle &&
          primaryStyle.animationName !== 'none' &&
          primaryStyle.animationPlayState === 'paused' &&
          Math.abs(progressRatio - 0.85) <= 0.03 &&
          !!glowStyle && parseFloat(glowStyle.opacity) >= 0.9;
        const valid = !!layer && getComputedStyle(layer).display !== 'none' &&
          !!canvas && canvas.width >= 1280 && canvas.height >= 720 &&
          !!spinner && visible(spinner) && progressFrozen &&
          !!title && title.textContent.trim() === 'Starting Retrobat' &&
          !!message && message.textContent.trim() === 'Requesting stream from host...' &&
          !!encryption && visible(encryption) && encryption.classList.contains('encrypted') &&
          !!encryptionIcon && encryptionIcon.textContent.trim() === 'lock' &&
          !!encryptionMessage && encryptionMessage.textContent.trim() === 'Using a secure connection';
        return { ok: valid, detail: 'production starfield ' +
          (canvas && canvas.width >= 1280 ? 'initialized' : 'missing') +
          '; Black & Orange theme; progress bar paused at ' +
          Math.round(progressRatio * 100) + '% with leading glow ' +
          (glowStyle && parseFloat(glowStyle.opacity) >= 0.9 ? 'illuminated' : 'dim') +
          '; Starting Retrobat title and real startup status present; encrypted connection indicator ' +
          (encryption && encryption.classList.contains('encrypted') ? 'green' : 'missing') };
      }      if (name === 'settings') {
        const paneVisible = visible(document.getElementById('interfaceSettings')) &&
          visible(document.getElementById('settings-right-pane'));
        const selector = document.getElementById('themeSelector');
        const original = selector && selector.querySelector('[data-theme="original"]');
        const blackOrange = selector && selector.querySelector('[data-theme="black-orange"]');
        const originalCheck = original && original.querySelector('.theme-card-check');
        const originalSelected = !!original && original.classList.contains('is-selected') &&
          original.getAttribute('aria-pressed') === 'true';
        const originalCheckVisible = !!originalCheck &&
          getComputedStyle(originalCheck).display !== 'none';
        const blackOrangeFocused = !!selector && !!blackOrange &&
          document.activeElement === selector &&
          blackOrange.classList.contains('is-focused-theme');
        const blackOrangeNotSelected = !!blackOrange &&
          !blackOrange.classList.contains('is-selected') &&
          blackOrange.getAttribute('aria-pressed') === 'false';
        const themeStatesValid = originalSelected && originalCheckVisible &&
          blackOrangeFocused && blackOrangeNotSelected;
        return { ok: paneVisible && themeStatesValid,
          detail: 'interface settings pane visible; Original selected/check ' +
            (originalSelected && originalCheckVisible ? 'yes' : 'no') +
            '; Black & Orange focused without selection ' +
            (blackOrangeFocused && blackOrangeNotSelected ? 'yes' : 'no') };
      }
      if (name === 'hosts' || name === 'apps' || name === 'audio' || name === 'gamepad') {
        const wave = document.querySelector('#main-content > .ambient-wave-wrapper');
        const waveCanvas = wave && wave.querySelector('canvas.ambient-wave-webgl');
        const waveRect = wave && wave.getBoundingClientRect();
        const waveVisible = !!wave && !!waveCanvas && waveCanvas.width > 0 &&
          waveCanvas.height > 0 && getComputedStyle(wave).display !== 'none' &&
          waveRect.height > 0;
        if (!waveVisible) {
          return { ok: false, detail: 'production Waves background missing or not visible' };
        }
      }
      if (name === 'hosts') {
        const cards = Array.from(document.querySelectorAll(
          '#host-grid > #addHostContainer, #host-grid > .host-container'));
        const hostCards = cards.filter((card) => card.classList.contains('host-container'));
        const clip = document.getElementById('hosts-carousel-clip');
        const viewport = document.getElementById('hosts-carousel-viewport');
        const addHostFirst = cards.length === 5 && cards[0].id === 'addHostContainer';
        const clipRect = clip && clip.getBoundingClientRect();
        const viewportRect = viewport && viewport.getBoundingClientRect();
        const cardDimensionsValid = cards.length === 5 && cards.every((card) =>
          card.offsetWidth === 285 && card.offsetHeight === 235);
        const clipGeometryValid = !!clipRect && !!viewportRect &&
          clipRect.width > 0 && clipRect.left >= viewportRect.left &&
          clipRect.right <= viewportRect.right;
        // Only the first carousel page must be inside the clip. Later cards
        // intentionally extend beyond it and are revealed by carousel paging.
        const firstPageCards = clipRect ? cards.filter((card) => {
          const rect = card.getBoundingClientRect();
          return rect.width > 0 && rect.left >= clipRect.left - 1 &&
            rect.right <= clipRect.right + 1;
        }) : [];
        const viewportStyle = viewport && getComputedStyle(viewport);
        const horizontalPadding = viewportStyle
          ? (parseFloat(viewportStyle.paddingLeft) || 0) +
            (parseFloat(viewportStyle.paddingRight) || 0)
          : 0;
        const firstCardStyle = cards[0] && getComputedStyle(cards[0]);
        const step = cards[0] ? cards[0].offsetWidth +
          (parseFloat(firstCardStyle.marginLeft) || 0) +
          (parseFloat(firstCardStyle.marginRight) || 0) : 0;
        const expectedFirstPageCount = step > 0 && viewport
          ? Math.min(4, cards.length, Math.max(1,
            Math.floor((viewport.clientWidth - horizontalPadding) / step)))
          : 0;
        const clippingValid = expectedFirstPageCount > 0 &&
          firstPageCards.length === expectedFirstPageCount;
        const dimensionsValid = addHostFirst && cardDimensionsValid &&
          clipGeometryValid && clippingValid;
        const statuses = ['host-center-icon--connected', 'host-center-icon--unpaired',
          'host-center-icon--disconnected'];
        const statesValid = statuses.every((cls) =>
          hostCards.some((card) => card.querySelector('.' + cls)));
        const focusedHost = document.getElementById('host-container-demo-online');
        const focusedHostRect = focusedHost && focusedHost.getBoundingClientRect();
        const focusedHostValid = !!focusedHost &&
          focusedHost.classList.contains('hovered') &&
          !!focusedHostRect && focusedHostRect.width >= focusedHost.offsetWidth * 1.19 &&
          getComputedStyle(focusedHost).boxShadow !== 'none';
        const expectedVisibleButtons = [
          'settingsBtn', 'refreshHostsBtn', 'gamepadTestBtn',
          'localAudioTestBtn', 'supportBtn'
        ];
        const expectedHiddenButtons = ['regenerateAppImagesBtn', 'restoreDefaultsBtn'];
        const visibleButtonsValid = expectedVisibleButtons.every((id) => {
          const button = document.getElementById(id);
          return !!button && !button.hidden && visible(button);
        });
        const hiddenButtonsValid = expectedHiddenButtons.every((id) => {
          const button = document.getElementById(id);
          return !!button && !visible(button);
        });
        const headerButtonsValid = visibleButtonsValid && hiddenButtonsValid;
        const goBack = document.getElementById('goBackBtn');
        const goBackHidden = !!goBack && !visible(goBack);
        return { ok: dimensionsValid && statesValid && focusedHostValid && headerButtonsValid && goBackHidden && summaryBarValid,
          detail: cards.length + ' host cards including the first Add Host card; ' +
            '285x235 dimensions ' + (cardDimensionsValid ? 'valid' : 'invalid') +
            '; carousel clip ' + (clipGeometryValid ? 'valid' : 'invalid') +
            '; first page ' + firstPageCards.length + '/' + expectedFirstPageCount +
            ' cards visible; requested states ' + (statesValid ? 'present' : 'missing') +
            '; header buttons Settings/Rescan/Gamepad Test/Local Sound Test/Support ' +
            (visibleButtonsValid ? 'visible' : 'incorrect') +
            '; Go Back ' + (goBackHidden ? 'hidden' : 'incorrect') +
            '; Regenerate Images/Restore Defaults ' + (hiddenButtonsValid ? 'hidden' : 'incorrect') +
            '; Gaming PC focused and enlarged ' + (focusedHostValid ? 'yes' : 'no') + summaryDetail };
      }
      if (name === 'apps') {
        const cards = Array.from(document.querySelectorAll('#game-grid > .game-container'));
        const visibleCards = cards.filter((card) => {
          const rect = card.getBoundingClientRect();
          return rect.width > 0 && rect.height > 0 && rect.top >= 0 &&
            rect.left >= 0 && rect.bottom <= innerHeight && rect.right <= innerWidth;
        });
        const dimensionsValid = cards.length === 18 && cards.every((card) =>
          Math.abs(card.offsetWidth - 215) <= 2 &&
          Math.abs(card.offsetHeight - 275) <= 1);
        const rowOffsets = Array.from(new Set(cards.map((card) => card.offsetTop))).sort((a, b) => a - b);
        const secondRowCards = rowOffsets.length >= 2
          ? cards.filter((card) => card.offsetTop === rowOffsets[1])
          : [];
        const selectedRunningCard = secondRowCards[2];
        const active = !!selectedRunningCard &&
          selectedRunningCard.classList.contains('current-game-active') &&
          selectedRunningCard.classList.contains('hovered') &&
          selectedRunningCard.classList.contains('game-container');
        const firstTitle = cards[0]?.querySelector('.game-title')?.textContent.trim();
        const fourthTitle = cards[3]?.querySelector('.game-title')?.textContent.trim();
        const titles = cards.map((card) => card.querySelector('.game-title')?.textContent.trim());
        const catalogueTitlesValid = firstTitle === 'Desktop' && fourthTitle === 'Retrobat' &&
          !titles.includes('Cyberpunk 2077') &&
          ['Castlevania: Lords of Shadow – Ultimate Edition', 'Prince of Persia: The Forgotten Sands',
            'Rise of the Tomb Raider', 'Sine Mora EX'].every((title) => titles.includes(title));
        const artworkTitles = ['Desktop', 'Castlevania: Lords of Shadow – Ultimate Edition',
          'Prince of Persia: The Forgotten Sands', 'Sine Mora EX'];
        const artworkValid = artworkTitles.every((title) => {
          const card = cards.find((item) => item.querySelector('.game-title')?.textContent.trim() === title);
          const image = card && card.querySelector('img');
          return !!image && image.complete && image.naturalWidth > 0;
        });
        const desktopImage = cards[0]?.querySelector('img');
        const desktopPositionValid = !!desktopImage &&
          getComputedStyle(desktopImage).objectPosition === '25% 65%';
        const catalogueValid = catalogueTitlesValid && artworkValid && desktopPositionValid;
        const gamepadButton = document.getElementById('gamepadTestBtn');
        const gamepadButtonVisible = !!gamepadButton && !gamepadButton.hidden && visible(gamepadButton);
        return { ok: dimensionsValid && visibleCards.length >= 12 && active && catalogueValid && gamepadButtonVisible && summaryBarValid,
          detail: cards.length + ' cards at production dimensions (215x275); ' +
            visibleCards.length + ' fully visible in the 1080p viewport; catalogue titles ' +
            (catalogueTitlesValid ? 'valid' : 'invalid') + '; target artwork loaded ' +
            (artworkValid ? 'yes' : 'no') + '; Desktop crop position ' +
            (desktopPositionValid ? 'valid' : 'invalid') + '; third card of second row selected/running ' +
            (active ? 'present' : 'missing') + '; Gamepad Test button ' +
            (gamepadButtonVisible ? 'visible' : 'missing') + summaryDetail };
      }
      if (name === 'audio') {
        const dialog = document.getElementById('localAudioTestDialog');
        const playButton = document.getElementById('localAudioTestPlay');
        const playHighlighted = !!playButton && playButton.classList.contains('hovered');
        const playHasDomFocus = !!playButton && document.activeElement === playButton;
        const playFocused = playHighlighted && playHasDomFocus;
        const cards = Array.from(document.querySelectorAll('#game-grid > .game-container'));
        const titles = cards.map((card) => card.querySelector('.game-title')?.textContent.trim());
        const catalogueValid = cards.length === 15 && new Set(titles).size === 15;
        const gamepadButton = document.getElementById('gamepadTestBtn');
        const gamepadButtonVisible = !!gamepadButton && !gamepadButton.hidden && visible(gamepadButton);
        return { ok: !!dialog && dialog.open && visible(dialog) && playFocused && catalogueValid && gamepadButtonVisible && summaryBarValid,
          detail: 'local sound test dialog open; 15 unique audio-only cards ' +
            (catalogueValid ? 'present' : 'invalid') + '; Play DOM focus ' +
            (playHasDomFocus ? 'yes' : 'no') + '; highlighted ' +
            (playHighlighted ? 'yes' : 'no') + '; Gamepad Test button ' +
            (gamepadButtonVisible ? 'visible' : 'missing') + summaryDetail };
      }
      if (name === 'stream-menu') {
        const background = document.getElementById('screenshot-stream-menu-video');
        const dialog = document.getElementById('streamMenuDialog');
        const options = dialog ? dialog.querySelectorAll('button.stream-menu-option') : [];
        const statsOption = document.getElementById('streamMenuToggleStats');
        const surroundOption = document.getElementById('streamMenuToggleSurroundUpmix');
        const backgroundLoaded = !!background && background.complete &&
          background.naturalWidth >= 960 && visible(background);
        const dialogVisible = !!dialog && dialog.open && visible(dialog);
        const focusedOption = !!statsOption && document.activeElement === statsOption &&
          statsOption.classList.contains('hovered');
        const surroundOptionDisabled = !!surroundOption && surroundOption.disabled &&
          surroundOption.getAttribute('aria-disabled') !== 'false';
        return {
          ok: backgroundLoaded && dialogVisible && options.length >= 10 &&
            focusedOption && surroundOptionDisabled,
          detail: 'Zelda video background ' + (backgroundLoaded ? 'loaded' : 'missing') +
            '; production stream menu ' + (dialogVisible ? 'open' : 'closed') +
            '; ' + options.length + ' menu options; Show performance stats focused ' +
            (focusedOption ? 'yes' : 'no') + '; Virtual Surround control present and disabled ' +
            (surroundOptionDisabled ? 'yes' : 'no')
        };
      }
      if (name === 'gamepad') {
        const expectedVisibleButtons = [
          'settingsBtn', 'refreshHostsBtn', 'gamepadTestBtn',
          'localAudioTestBtn', 'supportBtn'
        ];
        const expectedHiddenButtons = ['regenerateAppImagesBtn', 'restoreDefaultsBtn'];
        const visibleButtonsValid = expectedVisibleButtons.every((id) => {
          const button = document.getElementById(id);
          return !!button && !button.hidden && visible(button);
        });
        const hiddenButtonsValid = expectedHiddenButtons.every((id) => {
          const button = document.getElementById(id);
          return !!button && !visible(button);
        });
        const headerButtonsValid = visibleButtonsValid && hiddenButtonsValid;
        const dialog = document.getElementById('gamepadTestDialog');
        const svg = dialog && dialog.querySelector('#gamepadTestSvg');
        const activeButton = dialog && dialog.querySelector('#gamepadTestA.gamepad-test-active');
        const arrow = dialog && dialog.querySelector('#gamepadTestLeftStickArrow');
        const psDiagram = !!svg && /PlayStation/.test(svg.getAttribute('aria-label') || '');
        const stickMoved = !!arrow && arrow.getAttribute('opacity') === '1' &&
          /L\s+\d/.test(arrow.getAttribute('d') || '');
        const goBack = document.getElementById('goBackBtn');
        const goBackHidden = !!goBack && !visible(goBack);
        const valid = !!dialog && dialog.open && visible(dialog) &&
          psDiagram && !!activeButton && stickMoved;
        return { ok: valid && summaryBarValid && headerButtonsValid && goBackHidden, detail: 'PlayStation controller dialog ' +
          (psDiagram ? 'present' : 'missing') + '; active face button ' +
          (activeButton ? 'shown' : 'missing') + '; diagonal left-stick indicator ' +
          (stickMoved ? 'shown' : 'missing') + '; Hosts header buttons Settings/Rescan/Gamepad Test/Local Sound Test/Support ' +
          (visibleButtonsValid ? 'visible' : 'incorrect') +
          '; Go Back ' + (goBackHidden ? 'hidden' : 'incorrect') +
          '; Regenerate Images/Restore Defaults ' + (hiddenButtonsValid ? 'hidden' : 'incorrect') +
          summaryDetail };
      }
      const background = document.getElementById('screenshot-gameplay-background');
      const stats = document.getElementById('performance-stats');
      const pills = stats.querySelectorAll('.performance-stats-pill');
      const gauges = stats.querySelectorAll('.performance-stats-hardware-gauge');
      const graphs = ['#performance-stats-capture-graph', '#performance-stats-graph',
        '#performance-stats-host-graph'];
      const graphSetValid = graphs.every((selector) => visible(stats.querySelector(selector)));
      const codecRows = Array.from(stats.querySelectorAll('.performance-stats-row')).map((row) => row.textContent).join(' ');
      const complete = pills.length === 18 && gauges.length === 4 &&
        stats.querySelectorAll('.performance-stats-row').length === 14 &&
        graphSetValid && /HEVC/.test(codecRows) && /E-AC-3/.test(codecRows) &&
        !!stats.querySelector('.performance-stats-hdr-rainbow') &&
        stats.querySelector('.performance-stats-pill[data-pill="hdr"].is-active') &&
        stats.querySelector('.performance-stats-pill[data-pill="ddplus"].is-active') &&
        (() => {
          const status = stats.querySelector('#performanceStatsEncryptionStatus');
          return !!status && visible(status) &&
            status.classList.contains('encrypted') &&
            status.querySelector('.stream-encryption-icon')?.textContent === 'lock' &&
            /Using a secure connection/.test(status.textContent);
        })();
      return { ok: visible(background) && visible(stats) && complete,
        detail: pills.length + ' pills, ' + gauges.length + ' host gauges, ' +
          (graphSetValid ? 'three graphs' : 'missing graphs') +
          '; HEVC/HDR/E-AC-3 markers ' + (complete ? 'present' : 'incomplete') };
    }, name);
    if (!validation.ok) {
      throw new Error('Screenshot scenario "' + name + '" did not meet its visual checks: ' + validation.detail);
    }
    console.log('Validated ' + name + ': ' + validation.detail);

    await mkdir(outputDir, { recursive: true });
    const output = resolve(outputDir, 'moonlight-' + name + '.jpg');
    const captureGeometry = await page.evaluate((name) => {
      const bar = document.getElementById('configSummaryBar');
      const rect = bar && bar.getBoundingClientRect();
      const required = ['hosts', 'apps', 'gamepad', 'audio'].includes(name);
      return {
        viewport: { width: innerWidth, height: innerHeight },
        scroll: { x: scrollX, y: scrollY },
        summaryBar: rect ? {
          left: rect.left,
          top: rect.top,
          right: rect.right,
          bottom: rect.bottom,
          width: rect.width,
          height: rect.height,
          position: getComputedStyle(bar).position,
          display: getComputedStyle(bar).display
        } : null,
        summaryAligned: !required || (!!rect &&
          getComputedStyle(bar).position === 'fixed' &&
          getComputedStyle(bar).display === 'flex' &&
          Math.abs(rect.left) <= 0.5 &&
          Math.abs(rect.right - innerWidth) <= 0.5 &&
          Math.abs(rect.bottom - innerHeight) <= 0.5)
      };
    }, name);
    if (captureGeometry.scroll.x !== 0 || captureGeometry.scroll.y !== 0 ||
        captureGeometry.viewport.width !== viewport.width ||
        captureGeometry.viewport.height !== viewport.height ||
        !captureGeometry.summaryAligned) {
      throw new Error('Screenshot capture geometry changed after validation: ' +
        JSON.stringify(captureGeometry));
    }
    // Preserve the live stream-transition progress background and its
    // deterministic progress-bar freeze. Other still scenarios can disable
    // finite animations at capture time as a final safeguard.
    const screenshotOptions = {
      path: output,
      type: 'jpeg',
      quality: 75,
      fullPage: false
    };
    if (name !== 'stream-transition') {
      screenshotOptions.animations = 'disabled';
    }
    await page.screenshot(screenshotOptions);
    console.log('Rendered ' + output + ' (' + viewport.width + 'x' + viewport.height + ')');
    if (name === 'apps') {
      const count = await page.locator('#game-grid > .game-container').count();
      if (count !== 18) throw new Error('Apps screenshot fixture has ' + count + ' cards; expected exactly 18 for the reduced-card diagnostic test.');
      console.log('Apps fixture: exactly 18 cards at production CSS dimensions; third card of the second row is selected and marked as running.');
    }
    await page.close();
  }
} finally {
  await browser.close();
}
