import QtQuick

QtObject {
	id: root

	property var binding: null
	property var value: undefined
	property bool valid: false
	property string error: ""
	property bool ready: false
	readonly property bool allowed: !binding || (valid &&
		value === (binding.equals === undefined ? true : binding.equals))

	signal updated()

	function refresh() {
		var nextValue = undefined;
		var nextValid = false;
		var nextError = "";
		if (!binding) {
			nextValid = true;
		} else if (typeof binding.endpoint !== "string" || !binding.endpoint ||
				   typeof binding.field !== "string" || !binding.field) {
			nextError = "State binding requires endpoint and field";
		} else {
			var snapshot = serviceClient.stateSnapshot(binding.endpoint);
			if (!snapshot) {
				nextError = "Cannot read State " + binding.endpoint + ": " + serviceClient.lastError;
			} else {
				try {
					var parsed = JSON.parse(snapshot);
					if (!parsed || typeof parsed !== "object" || Array.isArray(parsed) ||
						!Object.prototype.hasOwnProperty.call(parsed, binding.field)) {
						nextError = "Missing State field: " + binding.endpoint + "." + binding.field;
					} else {
						nextValue = parsed[binding.field];
						nextValid = true;
					}
				} catch (e) {
					nextError = "Invalid State JSON for " + binding.endpoint + ": " + e.message;
				}
			}
		}
		value = nextValue;
		error = nextError;
		valid = nextValid;
		updated();
	}

	onBindingChanged: if (ready) refresh()
	Component.onCompleted: {
		ready = true;
		refresh();
	}

	property Connections notifications: Connections {
		target: serviceClient
		function onRegistryChanged() { root.refresh(); }
		function onStateChanged(name, payload) {
			// Read the current snapshot instead of replaying an older queued payload.
			if (root.binding && name === root.binding.endpoint)
				root.refresh();
		}
	}
}
