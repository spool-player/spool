const seen = new WeakSet();

export function createSource() { return { seen() { return seen.has({}); } }; }
