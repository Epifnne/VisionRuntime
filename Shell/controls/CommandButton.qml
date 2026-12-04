import QtQuick
import QtQuick.Controls

// Command button bound to a Command endpoint. Invokes the command through
// the binding layer; failures surface via serviceClient.lastError.
Button {
	id: root

	property string endpoint: ""
	property string label: ""
	property var enabledWhen: null

	text: (root.label || root.endpoint) + (enableState.error ? "\n" + enableState.error : "")
	implicitWidth: 120
	enabled: enableState.allowed
	ToolTip.visible: hovered && enableState.error !== ""
	ToolTip.text: enableState.error

	StateBinding {
		id: enableState
		binding: root.enabledWhen
	}

	onClicked: {
		enableState.refresh();
		if (enableState.allowed)
			serviceClient.invokeCommand(root.endpoint);
	}
}
