#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QJSValue>
#include <QQmlComponent>
#include <QQmlEngine>

#include <memory>

using SpoolTests::require;

// A page is opened while the QML engine collects its garbage, over and over.
// What the page declares must still have its properties afterwards; see
// common/WholeCollections.h.
SPOOL_TEST_MAIN("qml-collection")
{
    QCoreApplication app(argc, argv);
    QQmlEngine engine;

    // More than the engine marks in one timed step, and marked before the page.
    const QJSValue held = engine.evaluate(QStringLiteral(R"((() => {
        const objects = Array.from({ length: 40000 }, () => ({}))
        let references = objects.map((_, i) => objects[i * 7919 % objects.length])
        while (references.length < 8000000)
            references = references.concat(references)
        return references
    })())"));
    require(held.isArray(), "the engine holds enough to mark");

    // The item around the helper is complete, the page is not: everything after
    // it is time in which a collection can start.
    const QByteArray rest = QByteArray("QtObject { property int unused }\n").repeated(200);
    QQmlComponent component(&engine);
    component.setData("import QtQuick\n"
                      "Item {\n"
                      "component Helper: QtObject { property int kept: 7 }\n"
                      "component Page: Item {\n"
                      "Item { Helper { objectName: 'helper' } }\n"
            + rest
            + "}\n"
              "Page {}\n"
              "}\n",
        QUrl(QStringLiteral("qrc:/QmlCollectionTest.qml")));
    require(component.isReady(), "the page compiles");

    QObject window;
    for (int i = 0; i < 1000; ++i) {
        const std::unique_ptr<QObject> page(component.create());
        require(page != nullptr, "the page opens");
        page->setParent(&window);
        auto *helper = page->findChild<QObject *>(QStringLiteral("helper"));
        require(helper != nullptr, "the page has its helper");
        // A collection that is still running goes on from the event loop.
        for (int step = 0; step < 20; ++step)
            QCoreApplication::processEvents();
        require(helper->property("kept").toInt() == 7, "an object on an open page lost its properties");
    }
    return 0;
}
