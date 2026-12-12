/***********************************************************************
 * homekit-ratgdo web page javascript functions shared by index.html
 * (functions.js) and logs.html (logs.js). Both pages load this first.
 *
 */
/* exported uuidv4 */

// Generate a UUID.  Cannot use crypto.randomUUID() because that will only run
// in a secure environment, which is not possible with ratgdo.
function uuidv4() {
    return "10000000-1000-4000-8000-100000000000".replace(/[018]/g, c =>
        (+c ^ crypto.getRandomValues(new Uint8Array(1))[0] & 15 >> +c / 4).toString(16)
    );
}
