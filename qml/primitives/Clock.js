.pragma library

// 5:00, 45:00 or 1:02:03
function format(seconds) {
    const total = Math.max(0, Math.floor(seconds || 0))
    const hours = Math.floor(total / 3600)
    const minutes = Math.floor((total % 3600) / 60)
    const remainder = total % 60
    const clock = String(minutes).padStart(hours > 0 ? 2 : 1, "0") + ":" + String(remainder).padStart(2, "0")
    return hours > 0 ? hours + ":" + clock : clock
}
