/***********************************************************************
 * homekit-ratgdo web page javascript functions shared by index.html
 * (functions.js) and logs.html (logs.js). Both pages load this first.
 *
 */
/* exported initClientUUID, setRepoLinks */

// Generate a UUID.  Cannot use crypto.randomUUID() because that will only run
// in a secure environment, which is not possible with ratgdo.
function uuidv4() {
    return "10000000-1000-4000-8000-100000000000".replace(/[018]/g, c =>
        (+c ^ crypto.getRandomValues(new Uint8Array(1))[0] & 15 >> +c / 4).toString(16)
    );
}

// v27/v28: persist the SSE client UUID in localStorage under `key` so a page
// reload reuses the same subscription slot instead of leaking the previous
// one. Pre-v27, every reload allocated a fresh UUID + slot and a few quick
// reloads could fill every SSE channel before the firmware orphan sweep
// freed them. If storage is blocked (private browsing on iOS Safari,
// restrictive tracking-prevention modes) fall back to a per-load UUID — not
// ideal, but the firmware sweep still catches the leak.
// Also registers the best-effort slot release on page unload, so the browser
// frees the SSE slot without waiting for the sweep timeout. sendBeacon does
// not block navigation and survives backgrounding on most browsers; on the
// ones it doesn't (mobile Safari background tabs) the sweep is the safety
// net. No CSRF token: sendBeacon can't set custom headers, and the endpoint
// is intentionally unauthenticated (worst case is closing your own session
// early).
function initClientUUID(key) {
    let id;
    try {
        id = localStorage.getItem(key);
        if (!id) {
            id = uuidv4();
            localStorage.setItem(key, id);
        }
    } catch (e) {
        id = uuidv4();
    }
    window.addEventListener('beforeunload', () => {
        try {
            navigator.sendBeacon('rest/events/unsubscribe?id=' + id);
        } catch (e) {
            // sendBeacon unsupported — orphan sweep will catch it
        }
    });
    return id;
}

// Point the page's GitHub links at the repository this firmware was built from.
function setRepoLinks(user, repo) {
    const base = "https://github.com/" + user + "/" + repo;
    const links = {
        docsLink: base,
        contribLink: base + "/graphs/contributors",
        builtInWarning: base + "/blob/main/README.md#automatic-close",
        autoCloseWarningLink: base + "/blob/main/README.md#automatic-close",
    };
    for (const [id, href] of Object.entries(links)) {
        const elem = document.getElementById(id);
        if (elem) elem.href = href; // not every page has every link
    }
}
