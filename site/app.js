// SPDX-License-Identifier: MIT

(() => {
	const skins = {
		lunar: {
			src: './assets/screenshot.png',
			alt: 'The Omarchy Rocks Player — AIMVC Lunar skin running live',
			caption:
				'AIMVC Lunar — cyber-lunar cinema stage, 47 geometric SVGs, electric cyan/indigo obsidian palette, and Omarchy colors.toml sync.'
		},
		solunaria: {
			src: './assets/screenshot-solunaria.png',
			alt: 'The Omarchy Rocks Player — Solunaria Anunnaki Archive skin',
			caption:
				'Solunaria · Anunnaki Archive — observatory terrace, hammered-gold and Eridu-teal palette, and 7 sacred-geometry icon overrides.'
		},
		console: {
			src: './assets/omarchy-player-hero.webp',
			alt: 'Dark silhouette of the Omarchy Rocks player',
			caption:
				'Omarchy Rocks uses the OmarchyKit daemon for agent connections, encrypted local storage and signed playlist sharing.'
		}
	};

	const imgEl = document.getElementById('skin-preview-img');
	const capEl = document.getElementById('skin-preview-caption');

	document.querySelectorAll('[data-skin]').forEach((tab) => {
		tab.addEventListener('click', () => {
			const key = tab.getAttribute('data-skin');
			if (!key || !(key in skins) || !imgEl || !capEl) return;
			const item = skins[key];
			imgEl.setAttribute('src', item.src);
			imgEl.setAttribute('alt', item.alt);
			capEl.textContent = item.caption;
			document.querySelectorAll('[data-skin]').forEach((btn) => {
				const active = btn === tab;
				btn.classList.toggle('is-active', active);
				btn.setAttribute('aria-selected', String(active));
			});
		});
	});

	document.querySelectorAll('[data-copy-target]').forEach((btn) => {
		btn.addEventListener('click', async () => {
			const id = btn.getAttribute('data-copy-target');
			const el = id ? document.getElementById(id) : null;
			if (!el) return;
			try {
				await navigator.clipboard.writeText(el.textContent?.trim() || '');
				const prev = btn.textContent;
				btn.textContent = 'Copied';
				setTimeout(() => {
					btn.textContent = prev || 'Copy';
				}, 1500);
			} catch {
				// Ignore clipboard restrictions
			}
		});
	});
})();
