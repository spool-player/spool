import QtQuick
import Spool

Image {
    id: image

    required property url picture
    property bool resetting: false
    source: resetting ? "" : picture

    Connections {
        target: image.status === Image.Error ? Art : null

        function onRetryPicture(url) {
            if (!image.parent || !image.parent.visible || !image.Window.window || !image.picture.toString().startsWith(
                        "image://artwork/"))
                return
            if (decodeURIComponent(image.picture.toString().slice("image://artwork/".length)) !== url)
                return
            for (let ancestor = image.parent; ancestor; ancestor = ancestor.parent) {
                if (!ancestor.clip && ancestor.parent)
                    continue
                const rect = image.mapToItem(ancestor, 0, 0, image.width, image.height)
                if (rect.x >= ancestor.width || rect.y >= ancestor.height || rect.x + rect.width <= 0 || rect.y
                        + rect.height <= 0)
                    return
            }
            image.resetting = true
            image.resetting = false
        }
    }
}
