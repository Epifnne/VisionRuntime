import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

GroupBox {
	id: root

	property string endpoint: ""
	property var options: undefined
	property string optionsEndpoint: ""
	property var refresh: null
	property var enabledWhen: null
	property var currentValue: undefined
	property var draft: undefined
	property bool valueValid: false
	property bool dirty: false
	property bool ready: false
	property bool rebinding: false
	property var contextValue: undefined
	property bool contextValid: false
	property var choiceOptions: []
	property bool optionsValid: true
	property string optionsError: ""
	property string operationError: ""
	readonly property bool dropdown: options !== undefined || optionsEndpoint !== ""
	readonly property var parameter: {
		var all = serviceClient.parameters;
		for (var i = 0; i < all.length; ++i) {
			if (all[i].name === endpoint)
				return all[i];
		}
		return null;
	}
	readonly property bool editable: parameter && parameter.writable && valueValid &&
		(!refresh || contextValid) && enableState.allowed
	readonly property string errorText: operationError || refreshState.error ||
		enableState.error || optionsError || (dropdown && valueValid && optionsValid ?
			(choiceOptions.length === 0 ? "No options available" :
				(selectedIndex() < 0 ? "Current value unavailable/offline: " + String(currentValue) : "")) : "")

	implicitWidth: 220

	function matchesType(value) {
		if (!parameter)
			return false;
		switch (parameter.type) {
		case "integer": return typeof value === "number" && Number.isSafeInteger(value);
		case "decimal": return typeof value === "number" && isFinite(value);
		case "flag":
		case "boolean": return typeof value === "boolean";
		case "text": return typeof value === "string";
		default: return false;
		}
	}

	function selectedIndex() {
		for (var i = 0; i < choiceOptions.length; ++i) {
			if (choiceOptions[i].value === currentValue)
				return i;
		}
		return -1;
	}

	function syncEditor() {
		var editor = editorLoader.item;
		if (!editor)
			return;
		if (editor.editorKind === "select")
			editor.currentIndex = selectedIndex();
		else if (editor.editorKind === "flag")
			editor.checked = valueValid && draft === true;
		else
			editor.text = valueValid ? String(draft) : "";
	}

	function clearValue() {
		currentValue = undefined;
		draft = undefined;
		valueValid = false;
		dirty = false;
		syncEditor();
	}

	function readValue() {
		clearValue();
		if (!parameter) {
			operationError = "Unknown parameter: " + endpoint;
			return;
		}
		if (refresh && !contextValid)
			return;
		var value = serviceClient.readParameter(endpoint);
		if (value === undefined || value === null) {
			operationError = "Cannot read parameter " + endpoint + ": " + serviceClient.lastError;
			return;
		}
		if (!matchesType(value)) {
			operationError = "Invalid parameter type/value: " + endpoint;
			return;
		}
		currentValue = value;
		draft = value;
		valueValid = true;
		syncEditor();
	}

	function updateOptions() {
		var nextError = "";
		var list = optionsEndpoint ? optionsState.value : options;
		if (dropdown && !optionsEndpoint && list !== undefined) {
			// Profile properties may arrive as Qt sequences rather than JS arrays.
			try {
				list = JSON.parse(JSON.stringify(list));
			} catch (e) {
				nextError = "Invalid parameter options: " + e.message;
			}
		}
		if (dropdown && !nextError) {
			if (optionsEndpoint && !optionsState.valid) {
				nextError = optionsState.error;
			} else if (!Array.isArray(list)) {
				nextError = "Parameter options must be an array";
			} else {
				for (var i = 0; i < list.length; ++i) {
					if (!list[i] || typeof list[i].label !== "string" || !matchesType(list[i].value)) {
						nextError = "Invalid label/value in parameter options: " + endpoint;
						break;
					}
					for (var j = 0; j < i; ++j) {
						if (list[j].value === list[i].value) {
							nextError = "Duplicate value in parameter options: " + endpoint;
							break;
						}
					}
					if (nextError)
						break;
				}
			}
		}
		var nextOptions = dropdown && !nextError ? list : [];
		var unchanged = choiceOptions.length === nextOptions.length;
		for (var k = 0; unchanged && k < nextOptions.length; ++k) {
			unchanged = choiceOptions[k].label === nextOptions[k].label &&
				choiceOptions[k].value === nextOptions[k].value;
		}
		optionsError = nextError;
		optionsValid = nextError === "";
		if (!unchanged)
			choiceOptions = nextOptions;
		syncEditor();
	}

	function updateContext() {
		if (!ready || rebinding || !refresh)
			return;
		var valid = refreshState.valid && (typeof refreshState.value === "string" ||
			typeof refreshState.value === "boolean" ||
			(typeof refreshState.value === "number" && isFinite(refreshState.value)));
		if (!valid) {
			contextValid = false;
			clearValue();
			operationError = refreshState.error || "Refresh context must be a scalar State field";
			return;
		}
		var changed = !contextValid || contextValue !== refreshState.value;
		contextValue = refreshState.value;
		contextValid = true;
		if (changed || (!dirty && !(editorLoader.item && editorLoader.item.activeFocus))) {
			operationError = "";
			readValue();
		}
	}

	function rebind() {
		if (!ready)
			return;
		rebinding = true;
		clearValue();
		contextValue = undefined;
		contextValid = false;
		operationError = "";
		optionsState.refresh();
		enableState.refresh();
		refreshState.refresh();
		updateOptions();
		rebinding = false;
		if (refresh)
			updateContext();
		else
			readValue();
	}

	function commitValue(value) {
		var oldContext = contextValue;
		if (refresh) {
			refreshState.refresh();
			if (!contextValid || oldContext !== contextValue) {
				operationError = refreshState.error || "Editing object changed; input discarded";
				return false;
			}
		}
		enableState.refresh();
		if (!editable) {
			operationError = enableState.error || "Parameter is not editable";
			return false;
		}
		if (dropdown) {
			optionsState.refresh();
			updateOptions();
			var found = false;
			for (var i = 0; i < choiceOptions.length; ++i)
				found = found || choiceOptions[i].value === value;
			if (!optionsValid || !found) {
				operationError = optionsError || "Selected option is no longer available";
				syncEditor();
				return false;
			}
		}
		if (!matchesType(value)) {
			operationError = "Invalid parameter type/value: " + endpoint;
			return false;
		}
		if (!serviceClient.writeParameter(endpoint, value)) {
			operationError = "Cannot write parameter " + endpoint + ": " + serviceClient.lastError;
			syncEditor();
			return false;
		}
		operationError = "";
		readValue();
		return valueValid;
	}

	function apply() {
		var value = draft;
		if (parameter && (parameter.type === "integer" || parameter.type === "decimal")) {
			if (typeof value === "string" && !value.trim()) {
				operationError = "Numeric input must not be empty";
				return false;
			}
			value = Number(value);
		}
		return commitValue(value);
	}

	onEndpointChanged: rebind()
	onOptionsChanged: rebind()
	onOptionsEndpointChanged: rebind()
	onRefreshChanged: rebind()
	Component.onCompleted: {
		ready = true;
		rebind();
	}

	StateBinding {
		id: optionsState
		binding: root.optionsEndpoint ? ({ endpoint: root.optionsEndpoint, field: "options" }) : null
		onUpdated: if (root.ready && !root.rebinding) root.updateOptions()
	}
	StateBinding {
		id: refreshState
		binding: root.refresh
		onUpdated: root.updateContext()
	}
	StateBinding {
		id: enableState
		binding: root.enabledWhen
	}
	Connections {
		target: serviceClient
		function onRegistryChanged() { root.rebind(); }
	}

	ColumnLayout {
		anchors.fill: parent
		spacing: 4
		Label {
			Layout.fillWidth: true
			text: root.parameter ? (root.parameter.description || "") : "Unknown parameter: " + root.endpoint
			wrapMode: Text.Wrap
			color: "#888888"
			font.pixelSize: 11
		}
		RowLayout {
			Layout.fillWidth: true
			spacing: 8
			Loader {
				id: editorLoader
				Layout.fillWidth: true
				enabled: root.editable && (!root.dropdown ||
					(root.optionsValid && root.choiceOptions.length > 0))
				sourceComponent: root.dropdown ? selectEditor :
					(root.parameter && (root.parameter.type === "flag" ||
						root.parameter.type === "boolean") ? boolEditor : textEditor)
				onLoaded: root.syncEditor()
			}
			Button {
				objectName: "parameterApply"
				text: "Apply"
				visible: !root.dropdown
				enabled: root.editable && root.dirty
				onClicked: root.apply()
			}
		}
		Label {
			objectName: "parameterError"
			Layout.fillWidth: true
			visible: text !== ""
			text: root.errorText
			color: "#e53935"
			wrapMode: Text.Wrap
		}
	}

	Component {
		id: textEditor
		TextField {
			readonly property string editorKind: "text"
			objectName: "parameterText"
			placeholderText: root.parameter && root.parameter.minimum !== undefined ?
				">= " + root.parameter.minimum +
					(root.parameter.maximum !== undefined ? ", <= " + root.parameter.maximum : "") : ""
			selectByMouse: true
			onTextEdited: {
				root.draft = text;
				root.dirty = true;
			}
		}
	}
	Component {
		id: boolEditor
		CheckBox {
			readonly property string editorKind: "flag"
			objectName: "parameterFlag"
			onToggled: {
				root.draft = checked;
				root.dirty = true;
			}
		}
	}
	Component {
		id: selectEditor
		ComboBox {
			readonly property string editorKind: "select"
			objectName: "parameterSelect"
			model: root.choiceOptions
			textRole: "label"
			valueRole: "value"
			currentIndex: -1
			displayText: currentIndex < 0 ? "Select..." : currentText
			onActivated: function(index) {
				if (index < 0 || index >= root.choiceOptions.length)
					root.operationError = "Selected option is no longer available";
				else
					root.commitValue(root.choiceOptions[index].value);
				root.syncEditor();
			}
		}
	}
}
