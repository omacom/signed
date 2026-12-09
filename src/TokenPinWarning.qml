import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// What a token says about its PIN tries, shown above the PIN field. A wrong
// PIN counts against the token's limit, so the last try is unmissable and a
// locked token is never asked.
Label {
    property string pinState: "unknown"    // from backend.tokenPinState()

    Layout.fillWidth: true
    visible: pinState === "low" || pinState === "final" || pinState === "locked"
    wrapMode: Text.Wrap
    font.bold: pinState !== "low"
    color: pinState === "low" ? "#c77700" : "#d6323a"
    text: pinState === "final" ? qsTr("FINAL TRY: one more wrong PIN will lock the token.")
        : pinState === "locked" ? qsTr("The token's PIN is locked. Unlock it with the token's own tool; Signed can't do it.")
        : qsTr("The PIN was entered wrongly before. Only a few tries are left.")
}
