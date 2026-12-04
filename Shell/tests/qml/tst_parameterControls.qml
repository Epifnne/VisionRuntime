import QtQuick
import QtTest
import "../../controls"

TestCase {
	id: tests
	name: "ParameterControls"
	when: windowShown
	width: 800
	height: 600

	Component { id: nodeFactory; NodeView { width: 320 } }

	function init() { serviceClient.reset(); }
	function createControl(node) {
		var view = createTemporaryObject(nodeFactory, tests, { node: node });
		verify(view !== null);
		tryVerify(function() { return view.item !== null; });
		return view.item;
	}
	function edit(form, text) {
		var field = findChild(form, "parameterText");
		verify(field !== null);
		field.text = text;
		field.textEdited();
		return field;
	}
	function selection(serial, exposure) {
		serviceClient.setValue("exposure", exposure);
		serviceClient.setSnapshot("selection", JSON.stringify({serial: serial}));
	}

	function test_staticTypedSelectionAndFlag() {
		var form = createControl({type: "parameterSelect", endpoint: "rotation",
			options: [{label: "0 degrees", value: 0}, {label: "90 degrees", value: 90},
				{label: "180 degrees", value: 180}, {label: "270 degrees", value: 270}]});
		var combo = findChild(form, "parameterSelect");
		compare(form.errorText, "");
		compare(form.currentValue, 90);
		compare(form.choiceOptions.length, 4);
		compare(combo.currentIndex, 1);
		compare(combo.currentText, "90 degrees");
		combo.activated(2);
		compare(serviceClient.writes.length, 1);
		compare(serviceClient.writes[0].value, 180);
		compare(typeof serviceClient.writes[0].value, "number");
		compare(form.currentValue, 180);

		var flag = createControl({type: "parameterForm", endpoint: "overlay"});
		var checkbox = findChild(flag, "parameterFlag");
		verify(checkbox.checked);
		checkbox.checked = false;
		checkbox.toggled();
		verify(flag.apply());
		compare(serviceClient.writes[1].value, false);
	}

	function test_structuredProductCameraOptionsUseTheExistingDropdown() {
		verify(serviceClient.loadCameraProduct());
		var form = createControl({type: "parameterSelect", endpoint: "camera.serial",
			optionsEndpoint: "camera.devices"});
		var combo = findChild(form, "parameterSelect");
		compare(combo.currentText, "Model (serial-A)");
		var snapshot = JSON.parse(serviceClient.stateSnapshot("camera.devices"));
		compare(snapshot.error, "");
		compare(typeof snapshot.options[0].value, "string");
		combo.activated(1);
		compare(serviceClient.readParameter("camera.serial"), "serial-B");
		compare(serviceClient.writes.length, 1);
		compare(typeof serviceClient.writes[0].value, "string");
		verify(serviceClient.publishCameraOptions(true));
		tryVerify(function() { return form.choiceOptions.length === 0; });
		snapshot = JSON.parse(serviceClient.stateSnapshot("camera.devices"));
		compare(snapshot.error, "enumeration failed");
		verify(!combo.enabled);
		compare(serviceClient.readParameter("camera.serial"), "serial-B");
		verify(serviceClient.publishCameraOptions(false));
		tryCompare(combo, "currentIndex", 1);
		compare(serviceClient.writes.length, 1);
	}

	function test_dynamicOptionsOfflineEmptyAndRejectedWrite() {
		var form = createControl({type: "parameterSelect", endpoint: "camera",
			optionsEndpoint: "devices"});
		var combo = findChild(form, "parameterSelect");
		compare(combo.currentText, "Model (serial-A)");
		serviceClient.failWrites = true;
		combo.activated(1);
		compare(combo.currentIndex, 0);
		verify(form.errorText.indexOf("write rejected") >= 0);
		compare(serviceClient.writes.length, 0);
		serviceClient.failWrites = false;
		combo.activated(1);
		compare(serviceClient.writes[0].value, "serial-B");
		serviceClient.setSnapshot("devices", '{"options":[{"label":"A","value":"serial-A"}]}');
		compare(combo.currentIndex, -1);
		verify(form.errorText.indexOf("offline") >= 0);
		serviceClient.setSnapshot("devices", '{"options":[]}');
		verify(form.errorText.indexOf("No options") >= 0);
		verify(!combo.enabled);
		compare(serviceClient.readParameter("camera"), "serial-B");
		compare(serviceClient.writes.length, 1);
	}

	function test_invalidOptionsAndStateNeverSelect() {
		var form = createControl({type: "parameterSelect", endpoint: "rotation",
			optionsEndpoint: "devices"});
		verify(form.errorText.indexOf("Invalid label/value") >= 0);
		serviceClient.setSnapshot("devices", "broken");
		verify(form.errorText.indexOf("Invalid State JSON") >= 0);
		serviceClient.setSnapshot("devices", '{"other":[]}');
		verify(form.errorText.indexOf("Missing State field") >= 0);
		serviceClient.setSnapshot("devices", '{"options":[{"label":"90","value":"90"}]}');
		verify(!form.optionsValid);
		verify(!form.commitValue("90"));
		compare(serviceClient.writes.length, 0);
	}

	function test_refreshPreservesDraftButDiscardsOnContextSwitch() {
		var form = createControl({type: "parameterForm", endpoint: "exposure",
			refresh: {endpoint: "selection", field: "serial"}});
		var field = edit(form, "150");
		serviceClient.setValue("exposure", 125);
		serviceClient.setSnapshot("selection", '{"serial":"serial-A","revision":1}');
		compare(field.text, "150");
		verify(form.dirty);
		selection("serial-B", 300);
		compare(field.text, "300");
		verify(!form.dirty);
		verify(form.apply());
		compare(serviceClient.writes[0].value, 300);
		edit(form, "350");
		serviceClient.setValue("exposure", 500);
		serviceClient.setSnapshot("selection", '{"serial":"serial-C"}', false);
		verify(!form.apply());
		compare(field.text, "500");
		compare(serviceClient.writes.length, 1);
		verify(form.errorText.indexOf("object changed") >= 0);
	}

	function test_focusedCleanEditorAndOtherParametersRefresh() {
		var node = {type: "parameterForm", endpoint: "exposure",
			refresh: {endpoint: "selection", field: "serial"}};
		var form = createControl(node);
		var field = findChild(form, "parameterText");
		field.forceActiveFocus();
		serviceClient.setValue("exposure", 120);
		serviceClient.setSnapshot("selection", '{"serial":"serial-A","revision":1}');
		compare(field.text, "100");
		selection("serial-B", 200);
		compare(field.text, "200");
		var gain = createControl({type: "parameterForm", endpoint: "gain", refresh: node.refresh});
		var rotation = createControl({type: "parameterForm", endpoint: "rotation", refresh: node.refresh});
		serviceClient.setValue("gain", 5);
		serviceClient.setValue("rotation", 270);
		selection("serial-C", 400);
		compare(gain.currentValue, 5);
		compare(rotation.currentValue, 270);
		compare(form.currentValue, 400);
	}

	function test_readParseAndNumericErrorsAreVisible() {
		var form = createControl({type: "parameterForm", endpoint: "exposure",
			refresh: {endpoint: "selection", field: "serial"}});
		edit(form, "90junk");
		verify(!form.apply());
		verify(form.errorText.indexOf("Invalid parameter") >= 0);
		edit(form, " ");
		verify(!form.apply());
		verify(form.errorText.indexOf("empty") >= 0);
		serviceClient.failReads = true;
		selection("serial-B", 300);
		verify(!form.valueValid);
		compare(findChild(form, "parameterText").text, "");
		verify(form.errorText.indexOf("read rejected") >= 0);
		serviceClient.failReads = false;
		serviceClient.setSnapshot("selection", "{invalid");
		verify(!form.editable);
		verify(form.errorText.indexOf("Invalid State JSON") >= 0);
		selection("serial-C", 600);
		compare(form.currentValue, 600);
		compare(form.errorText, "");
	}

	function test_successfulWriteWithFailedReadDoesNotKeepOldValue() {
		var form = createControl({type: "parameterForm", endpoint: "exposure"});
		edit(form, "250");
		serviceClient.failReads = true;
		verify(!form.apply());
		compare(serviceClient.writes.length, 1);
		compare(serviceClient.writes[0].value, 250);
		verify(!form.valueValid);
		compare(findChild(form, "parameterText").text, "");
		verify(form.errorText.indexOf("read rejected") >= 0);
	}

	function test_registryAndEndpointRebindDropDraftAndOldPayload() {
		var view = createTemporaryObject(nodeFactory, tests,
			{node: {type: "parameterForm", endpoint: "exposure",
				refresh: {endpoint: "selection", field: "serial"}}});
		tryVerify(function() { return view.item !== null; });
		var form = view.item;
		edit(form, "999");
		serviceClient.setValue("exposure", 200);
		serviceClient.registryChanged();
		compare(findChild(form, "parameterText").text, "200");
		verify(!form.dirty);
		serviceClient.setSnapshot("selection", '{"serial":"serial-B"}', false);
		serviceClient.setValue("exposure", 300);
		serviceClient.stateChanged("selection", '{"serial":"serial-A"}');
		compare(form.contextValue, "serial-B");
		compare(form.currentValue, 300);
		edit(form, "999");
		view.node = {type: "parameterForm", endpoint: "gain"};
		compare(findChild(view.item, "parameterText").text, "2");
		verify(!view.item.dirty);
		view.node = {type: "parameterForm", endpoint: "overlay"};
		verify(findChild(view.item, "parameterFlag").checked);
		view.node = {type: "parameterSelect", endpoint: "rotation",
			options: [{label: "90", value: 90}]};
		compare(findChild(view.item, "parameterSelect").currentIndex, 0);
	}

	function test_stateEnabledConditionsAndCommitRecheck() {
		var condition = {endpoint: "availability", field: "canConfigure"};
		var form = createControl({type: "parameterForm", endpoint: "exposure",
			enabledWhen: condition});
		var select = createControl({type: "parameterSelect", endpoint: "camera",
			optionsEndpoint: "devices", enabledWhen: condition});
		var button = createControl({type: "commandButton", endpoint: "capture",
			enabledWhen: condition});
		verify(form.editable);
		verify(findChild(select, "parameterSelect").enabled);
		verify(button.enabled);
		edit(form, "150");
		serviceClient.setSnapshot("availability", '{"canConfigure":false}');
		verify(!form.editable);
		verify(!findChild(select, "parameterSelect").enabled);
		verify(!button.enabled);
		verify(!form.apply());
		compare(serviceClient.writes.length, 0);
		serviceClient.setSnapshot("availability", '{"canConfigure":true}');
		verify(form.apply());
		button.clicked();
		compare(serviceClient.commands, 1);
		serviceClient.setSnapshot("availability", '{"canConfigure":false}', false);
		button.clicked();
		compare(serviceClient.commands, 1);
		serviceClient.setSnapshot("availability", "{invalid");
		verify(form.errorText.indexOf("Invalid State JSON") >= 0 ||
			form.operationError !== "");
		verify(!button.enabled);
		var equalButton = createControl({type: "commandButton", endpoint: "capture",
			enabledWhen: {endpoint: "availability", field: "phase", equals: "idle"}});
		serviceClient.setSnapshot("availability", '{"canConfigure":true,"phase":"idle"}');
		verify(equalButton.enabled);
		serviceClient.setSnapshot("availability", '{"canConfigure":true,"phase":"busy"}');
		verify(!equalButton.enabled);
	}

	function test_unchangedEnableStatePreservesFocusAndInput() {
		var form = createControl({type: "parameterForm", endpoint: "exposure",
			refresh: {endpoint: "selection", field: "serial"},
			enabledWhen: {endpoint: "availability", field: "canConfigure"}});
		var field = findChild(form, "parameterText");
		field.forceActiveFocus();
		verify(field.activeFocus);
		serviceClient.setValue("exposure", 120);
		serviceClient.setSnapshot("availability", '{"canConfigure":true,"revision":1}');
		verify(field.activeFocus);
		serviceClient.setSnapshot("selection", '{"serial":"serial-A","revision":1}');
		compare(field.text, "100");
		edit(form, "150");
		serviceClient.setSnapshot("availability", '{"canConfigure":true,"revision":2}');
		verify(field.activeFocus);
		compare(field.text, "150");
		var select = createControl({type: "parameterSelect", endpoint: "camera",
			optionsEndpoint: "devices",
			enabledWhen: {endpoint: "availability", field: "canConfigure"}});
		var combo = findChild(select, "parameterSelect");
		combo.forceActiveFocus();
		combo.popup.open();
		tryCompare(combo.popup, "opened", true);
		keyClick(Qt.Key_Down);
		compare(combo.highlightedIndex, 1);
		serviceClient.setSnapshot("availability", '{"canConfigure":true,"revision":3}');
		verify(combo.popup.opened);
		compare(combo.highlightedIndex, 1);
		combo.popup.close();
	}

	function test_unchangedOptionStatePreservesFocusAndPopup() {
		var form = createControl({type: "parameterSelect", endpoint: "camera",
			optionsEndpoint: "devices"});
		var combo = findChild(form, "parameterSelect");
		combo.forceActiveFocus();
		combo.popup.open();
		tryCompare(combo.popup, "opened", true);
		keyClick(Qt.Key_Down);
		compare(combo.highlightedIndex, 1);
		serviceClient.setSnapshot("devices",
			'{"options":[{"label":"Model (serial-A)","value":"serial-A"},{"label":"Model (serial-B)","value":"serial-B"}]}');
		verify(combo.popup.opened);
		compare(combo.highlightedIndex, 1);
		compare(combo.currentIndex, 0);
		compare(serviceClient.writes.length, 0);
		combo.popup.close();
	}

	function test_staleOptionActivationIsRejectedExplicitly() {
		var form = createControl({type: "parameterSelect", endpoint: "camera",
			optionsEndpoint: "devices"});
		var combo = findChild(form, "parameterSelect");
		serviceClient.setSnapshot("devices", '{"options":[{"label":"A","value":"serial-A"}]}');
		combo.activated(1);
		verify(form.errorText.indexOf("no longer available") >= 0);
		compare(serviceClient.writes.length, 0);
		compare(serviceClient.readParameter("camera"), "serial-A");
	}
}
