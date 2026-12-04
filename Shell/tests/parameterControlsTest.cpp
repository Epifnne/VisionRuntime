#include <QtQuickTest/quicktest.h>
#include <QQmlContext>
#include <QQmlEngine>
#include <QVariant>

class ControlClient final : public QObject {
	Q_OBJECT
	Q_PROPERTY(QVariantList parameters READ parameters CONSTANT)
	Q_PROPERTY(QString lastError MEMBER lastError NOTIFY lastErrorChanged)
	Q_PROPERTY(bool failReads MEMBER failReads)
	Q_PROPERTY(bool failWrites MEMBER failWrites)
	Q_PROPERTY(QVariantList writes MEMBER writes)
	Q_PROPERTY(int commands MEMBER commands)
public:
	QString lastError;
	bool failReads = false;
	bool failWrites = false;
	QVariantList writes;
	int commands = 0;
	QVariantMap values;
	QVariantMap snapshots;

	QVariantList parameters() const {
		return {
			QVariantMap{{"name", "rotation"}, {"type", "integer"}, {"writable", true}},
			QVariantMap{{"name", "exposure"}, {"type", "decimal"}, {"writable", true}},
			QVariantMap{{"name", "gain"}, {"type", "decimal"}, {"writable", true}},
			QVariantMap{{"name", "camera"}, {"type", "text"}, {"writable", true}},
			QVariantMap{{"name", "overlay"}, {"type", "flag"}, {"writable", true}}
		};
	}
	Q_INVOKABLE void reset() {
		failReads = failWrites = false;
		lastError.clear();
		writes.clear();
		commands = 0;
		values = {{"rotation", 90}, {"exposure", 100.0}, {"gain", 2.0},
			{"camera", "serial-A"}, {"overlay", true}};
		snapshots = {
			{"devices", R"json({"options":[{"label":"Model (serial-A)","value":"serial-A"},{"label":"Model (serial-B)","value":"serial-B"}]})json"},
			{"selection", R"({"serial":"serial-A","revision":0})"},
			{"availability", R"({"canConfigure":true,"phase":"idle"})"}};
		emit registryChanged();
	}
	Q_INVOKABLE void setValue(const QString& name, const QVariant& value) {
		values.insert(name, value);
	}
	Q_INVOKABLE QVariant readParameter(const QString& name) {
		if (failReads || !values.contains(name)) {
			lastError = "read rejected";
			emit lastErrorChanged();
			return {};
		}
		return values.value(name);
	}
	Q_INVOKABLE bool writeParameter(const QString& name, const QVariant& value) {
		if (failWrites) {
			lastError = "write rejected";
			emit lastErrorChanged();
			return false;
		}
		writes.append(QVariantMap{{"name", name}, {"value", value}});
		values.insert(name, value);
		return true;
	}
	Q_INVOKABLE bool invokeCommand(const QString&) {
		++commands;
		return true;
	}
	Q_INVOKABLE QString stateSnapshot(const QString& name) {
		if (!snapshots.contains(name)) {
			lastError = "State not found";
			emit lastErrorChanged();
			return {};
		}
		return snapshots.value(name).toString();
	}
	Q_INVOKABLE void setSnapshot(const QString& name, const QString& payload, bool notify = true) {
		snapshots.insert(name, payload);
		if (notify) emit stateChanged(name, payload);
	}
signals:
	void registryChanged();
	void lastErrorChanged();
	void stateChanged(const QString& name, const QString& payload);
};

class ControlSetup final : public QObject {
	Q_OBJECT
public slots:
	void qmlEngineAvailable(QQmlEngine* engine) {
		engine->rootContext()->setContextProperty("serviceClient", &client_);
	}
private:
	ControlClient client_;
};

QUICK_TEST_MAIN_WITH_SETUP(parameterControls, ControlSetup)

#include "parameterControlsTest.moc"
