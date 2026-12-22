export const THEMES = [
    { value: 'amethyst', label: 'Amethyst' },
    { value: 'observiply', label: 'Observiply' },
    { value: 'ocean', label: 'Ocean' },
    { value: 'forest', label: 'Forest' },
    { value: 'sunset', label: 'Sunset' },
    { value: 'ruby', label: 'Ruby' }
];

export const DEFAULT_THEME = 'amethyst';
export const DEFAULT_MODE = 'dark';
const THEME_STORAGE_KEY = 'v1simple:theme';
const MODE_STORAGE_KEY = 'v1simple:colorMode';

const allowedThemes = new Set(THEMES.map(({ value }) => value));
const allowedModes = new Set(['dark', 'light']);

export function restorePreferences() {
    return applyPreferences({
        theme: localStorage.getItem(THEME_STORAGE_KEY),
        mode: localStorage.getItem(MODE_STORAGE_KEY)
    });
}

export function applyPreferences(preferences) {
    const root = document.documentElement;
    const theme = allowedThemes.has(preferences?.theme) ? preferences.theme : DEFAULT_THEME;
    const mode = allowedModes.has(preferences?.mode) ? preferences.mode : DEFAULT_MODE;

    root.dataset.theme = theme;
    root.classList.remove('dark', 'light');
    root.classList.add(mode);
    root.style.colorScheme = mode;
    localStorage.setItem(THEME_STORAGE_KEY, theme);
    localStorage.setItem(MODE_STORAGE_KEY, mode);

    const themeColor = document.querySelector('meta[name="theme-color"]');
    themeColor?.setAttribute('content', mode === 'dark' ? '#17151a' : '#f8f7f9');
    return { theme, mode };
}
