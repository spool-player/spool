.pragma library

// The `source` of an Image for an address from Art.url() or a remote
// snapshot. Qt can load none of Spool's own schemes; the artwork service can,
// and it is what adds an account's headers and keeps the picture on disk.
function source(url) {
    return /^(https?|spool-thumbnail|spool-artwork):/.test(url) ? "image://artwork/" + encodeURIComponent(url) : url
}
