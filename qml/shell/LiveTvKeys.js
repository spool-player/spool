.pragma library

// Channel keys work both over the picture and while reconnecting.
function route(live, key, phase, repeat, modifiers) {
    const step = key === Qt.Key_PageUp || key === Qt.Key_ChannelUp ? 1
               : key === Qt.Key_PageDown || key === Qt.Key_ChannelDown ? -1 : 0
    const digit = modifiers === Qt.NoModifier && key >= Qt.Key_0 && key <= Qt.Key_9 ? key - Qt.Key_0 : -1
    const separator = modifiers === Qt.NoModifier && (key === Qt.Key_Period || key === Qt.Key_Minus) && live.pendingNumber
    if (!step && digit < 0 && !separator && key !== Qt.Key_LastNumberRedial)
        return false
    if (phase === "press" && !repeat) {
        if (step > 0)
            live.channelUp()
        else if (step < 0)
            live.channelDown()
        else if (separator)
            live.enterSeparator()
        else if (digit >= 0)
            live.enterDigit(digit)
        else
            live.lastChannel()
    }
    return true
}
