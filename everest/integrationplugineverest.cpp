// SPDX-License-Identifier: GPL-3.0-or-later

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
*
* Copyright (C) 2013 - 2024, nymea GmbH
* Copyright (C) 2024 - 2025, chargebyte austria GmbH
*
* This file is part of nymea-plugins.
*
* nymea-plugins is free software: you can redistribute it and/or modify
* it under the terms of the GNU General Public License as published by
* the Free Software Foundation, either version 3 of the License, or
* (at your option) any later version.
*
* nymea-plugins is distributed in the hope that it will be useful,
* but WITHOUT ANY WARRANTY; without even the implied warranty of
* MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
* General Public License for more details.
*
* You should have received a copy of the GNU General Public License
* along with nymea-plugins. If not, see <https://www.gnu.org/licenses/>.
*
* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#include "integrationplugineverest.h"
#include "plugininfo.h"

#include "mqtt/everestmqttdiscovery.h"
#include "jsonrpc/everestevse.h"
#include "jsonrpc/everestjsonrpcdiscovery.h"
#include "rfid/everestrfidutils.h"

#include <QFileInfo>
#include <QPointer>
#include <QSharedPointer>

#include <hardwaremanager.h>
#include <nymeasettings.h>
#include <network/networkdevicediscovery.h>

static bool isRfidThingClass(const ThingClassId &thingClassId)
{
    return thingClassId == everestChargerAcRfidThingClassId || thingClassId == everestChargerPceThingClassId;
}

static bool isAcThingClass(const ThingClassId &thingClassId)
{
    return thingClassId == everestChargerAcThingClassId || isRfidThingClass(thingClassId);
}

IntegrationPluginEverest::IntegrationPluginEverest()
{

}

void IntegrationPluginEverest::init()
{
    m_rfidProvider = new RfidProviderClient(this);
    connect(m_rfidProvider, &RfidProviderClient::availabilityChanged, this, &IntegrationPluginEverest::updateRfidAvailability);
    connect(m_rfidProvider, &RfidProviderClient::tagDetected, this, [this](const QString &code, const QVariantMap &) {
        Thing *target = rfidTarget();
        if (!target || (target->stateValue("accessMode").toString() != QStringLiteral("rfid")
                        && !target->stateValue("rfidEnrollmentActive").toBool()))
            return;
        const EventType eventType = target->thingClass().eventTypes().findByName("tagDetected");
        emit emitEvent(Event(eventType.id(), target->id(),
                            ParamList() << Param(eventType.paramTypes().findByName("code").id(), code)));
    });
    m_rfidProvider->probe();
    QFileInfo enableMqttFileInfo(NymeaSettings::settingsPath() + "/everest-mqtt");
    m_useMqtt = enableMqttFileInfo.exists();
    if (m_useMqtt) {
        qCDebug(dcEverest()) << "MQTT API module autodetection enabled, found enable file" << enableMqttFileInfo.absoluteFilePath();
    } else {
        qCDebug(dcEverest()) << "MQTT API module autodetection disabled, the enable file" << enableMqttFileInfo.absoluteFilePath() << "does not exist.";
    }
}

void IntegrationPluginEverest::startMonitoringAutoThings()
{
    // Check localhost for a websocket RpcApi module

    // Let's check if we aleardy have a thing with those params
    if (myThings().filterByThingClassId(everestConnectionThingClassId).filterByParam(everestConnectionThingAddressParamTypeId, "127.0.0.1").isEmpty()) {

        // No localhost connection, trying to connect

        QUrl url;
        url.setScheme("ws");
        url.setHost("127.0.0.1");
        url.setPort(8080);

        qCDebug(dcEverest()) << "AutoSetup: There is no localhost everest connection set up. Checking everest RpcApi modules on" << url.toString();

        EverestJsonRpcClient *client = new EverestJsonRpcClient(this);
        connect(client, &EverestJsonRpcClient::availableChanged, this, [this, client](bool available){
            if (available) {
                qCDebug(dcEverest()) << "AutoSetup: Found JsonRpc interface on" << client->serverUrl().toString();

                QString title = QString("EVerest connection");
                ThingDescriptor descriptor(everestConnectionThingClassId, title);

                ParamList params;
                params.append(Param(everestConnectionThingAddressParamTypeId, client->serverUrl().host()));
                params.append(Param(everestConnectionThingMacAddressParamTypeId, QString()));
                params.append(Param(everestConnectionThingHostNameParamTypeId, QString()));
                params.append(Param(everestConnectionThingPortParamTypeId, client->serverUrl().port()));
                descriptor.setParams(params);

                qCDebug(dcEverest()) << "AutoSetup: Adding new localhost EVerest connection instances.";
                emit autoThingsAppeared(ThingDescriptors() << descriptor);

                client->disconnectFromServer();
                client->deleteLater();

                // Disable any auto setup retry logic...
                m_autodetectCounter = m_autodetectCounterLimit;
            }
        });

        connect(client, &EverestJsonRpcClient::connectionErrorOccurred, this, [this, client, url](){
            m_autodetectCounter++;

            if (m_autodetectCounter <= m_autodetectCounterLimit) {
                qCDebug(dcEverest()) << "AutoSetup: The connection to" << client->serverUrl().toString() << "failed. Retry" << m_autodetectCounter << "/" << m_autodetectCounterLimit << "in 15 seconds...";
                QTimer::singleShot(15000, client, [client, url](){
                    client->connectToServer(url);
                });
            } else {
                qCDebug(dcEverest()) << "AutoSetup: The connection to" << client->serverUrl().toString() << "failed after" << m_autodetectCounterLimit << "retries. Stopping AutoSetup.";
                client->disconnectFromServer();
                client->deleteLater();
            }
        });

        client->connectToServer(url);
    }

    if (m_useMqtt) {

        // Check on localhost if there is any EVerest instance running and if we have to set up a thing for this EV charger
        // Since this integration plugin is most liekly running on an EV charger running EVerest, the local instance should
        // be set up automatically. Additional instances in the network can still be added by running a normal network discovery

        EverestMqttDiscovery *mqttDiscovery = new EverestMqttDiscovery(nullptr, this);
        connect(mqttDiscovery, &EverestMqttDiscovery::finished, mqttDiscovery, &EverestMqttDiscovery::deleteLater);
        connect(mqttDiscovery, &EverestMqttDiscovery::finished, this, [this, mqttDiscovery](){

            ThingDescriptors descriptors;

            foreach (const EverestMqttDiscovery::Result &result, mqttDiscovery->results()) {

                // Create one EV charger foreach available connector on that host
                foreach(const QString &connectorName, result.connectors) {

                    QString title = QString("EVerest");
                    QString description = connectorName;
                    ThingDescriptor descriptor(everestMqttThingClassId, title, description);

                    qCInfo(dcEverest()) << "Discovered -->" << title << description;

                    ParamList params;
                    params.append(Param(everestMqttThingConnectorParamTypeId, connectorName));
                    params.append(Param(everestMqttThingAddressParamTypeId, result.networkDeviceInfo.address().toString()));
                    descriptor.setParams(params);

                    // Let's check if we aleardy have a thing with those params
                    bool thingExists = true;
                    Thing *existingThing = nullptr;
                    foreach (Thing *thing, myThings()) {
                        foreach(const Param &param, params) {
                            if (param.value() != thing->paramValue(param.paramTypeId())) {
                                thingExists = false;
                                break;
                            }
                        }

                        // The params are equal, we already have set up this thing
                        if (thingExists) {
                            existingThing = thing;
                        }
                    }

                    // Add only connectors we don't have set up yet
                    if (existingThing) {
                        qCDebug(dcEverest()) << "Discovered EVerest connector on localhost but we already set up this connector" << existingThing->name() << existingThing->params();
                    } else {
                        qCDebug(dcEverest()) << "Adding new EVerest connector on localhost" << title << params;
                        descriptors.append(descriptor);
                    }
                }
            }

            if (!descriptors.isEmpty()) {
                qCDebug(dcEverest()) << "Adding" << descriptors.count() << "new EVerest instances.";
                emit autoThingsAppeared(descriptors);
            }
        });

        mqttDiscovery->startLocalhost();
    }

}

void IntegrationPluginEverest::discoverThings(ThingDiscoveryInfo *info)
{
    qCDebug(dcEverest()) << "Start discovering Everest systems in the local network";
    if (!hardwareManager()->networkDeviceDiscovery()->available()) {
        qCWarning(dcEverest()) << "The network discovery is not available on this platform.";
        info->finish(Thing::ThingErrorUnsupportedFeature, QT_TR_NOOP("The network device discovery is not available."));
        return;
    }

    if (m_useMqtt) {
        if (info->thingClassId() == everestMqttThingClassId) {
            EverestMqttDiscovery *mqttDiscovery = new EverestMqttDiscovery(hardwareManager()->networkDeviceDiscovery(), this);
            connect(mqttDiscovery, &EverestMqttDiscovery::finished, mqttDiscovery, &EverestMqttDiscovery::deleteLater);
            connect(mqttDiscovery, &EverestMqttDiscovery::finished, info, [this, info, mqttDiscovery](){

                foreach (const EverestMqttDiscovery::Result &result, mqttDiscovery->results()) {

                    // Create one EV charger foreach available connector on that host
                    foreach(const QString &connectorName, result.connectors) {

                        QString title = QString("Everest (%1)").arg(connectorName);
                        QString description;
                        MacAddressInfo macInfo;

                        switch (result.networkDeviceInfo.monitorMode()) {
                        case NetworkDeviceInfo::MonitorModeMac:
                            macInfo = result.networkDeviceInfo.macAddressInfos().constFirst();
                            description = result.networkDeviceInfo.address().toString();
                            if (!macInfo.vendorName().isEmpty())
                                description += " - " + result.networkDeviceInfo.macAddressInfos().constFirst().vendorName();

                            break;
                        case NetworkDeviceInfo::MonitorModeHostName:
                            description = result.networkDeviceInfo.address().toString();
                            break;
                        case NetworkDeviceInfo::MonitorModeIp:
                            description = "Interface: " +  result.networkDeviceInfo.networkInterface().name();
                            break;
                        }

                        ThingDescriptor descriptor(everestMqttThingClassId, title, description);
                        qCInfo(dcEverest()) << "Discovered -->" << title << description;

                        // Note: the network device info already provides the correct set of parameters in order to be used by the monitor
                        // depending on the possibilities within this network. It is not recommended to fill in all information available.
                        // Only the information available depending on the monitor mode are relevant for the monitor.
                        ParamList params;
                        params.append(Param(everestMqttThingConnectorParamTypeId, connectorName));
                        params.append(Param(everestMqttThingMacAddressParamTypeId, result.networkDeviceInfo.thingParamValueMacAddress()));
                        params.append(Param(everestMqttThingHostNameParamTypeId, result.networkDeviceInfo.thingParamValueHostName()));
                        params.append(Param(everestMqttThingAddressParamTypeId, result.networkDeviceInfo.thingParamValueAddress()));
                        descriptor.setParams(params);

                        // Let's check if we aleardy have a thing with those params
                        bool thingExists = true;
                        Thing *existingThing = nullptr;
                        foreach (Thing *thing, myThings()) {
                            if (thing->thingClassId() != info->thingClassId())
                                continue;

                            foreach(const Param &param, params) {
                                if (param.value() != thing->paramValue(param.paramTypeId())) {
                                    thingExists = false;
                                    break;
                                }
                            }

                            // The params are equal, we already know this thing
                            if (thingExists)
                                existingThing = thing;
                        }

                        // Set the thing ID id we already have this device (for reconfiguration)
                        if (existingThing)
                            descriptor.setThingId(existingThing->id());

                        info->addThingDescriptor(descriptor);
                    }
                }

                // All discovery results processed, we are done
                info->finish(Thing::ThingErrorNoError);
            });

            mqttDiscovery->start();
            return;
        }
    }

    if (info->thingClassId() == everestConnectionThingClassId) {
        quint16 port = info->params().paramValue(everestConnectionDiscoveryPortParamTypeId).toUInt();
        EverestJsonRpcDiscovery *jsonRpcDiscovery = new EverestJsonRpcDiscovery(hardwareManager()->networkDeviceDiscovery(), port, this);
        connect(jsonRpcDiscovery, &EverestJsonRpcDiscovery::finished, jsonRpcDiscovery, &EverestJsonRpcDiscovery::deleteLater);
        connect(jsonRpcDiscovery, &EverestJsonRpcDiscovery::finished, info, [this, info, jsonRpcDiscovery, port](){

            foreach (const EverestJsonRpcDiscovery::Result &result, jsonRpcDiscovery->results()) {
                // Create one EV charger foreach available connector on that host
                QString title = QString("Everest connection");
                QString description;
                MacAddressInfo macInfo;

                switch (result.networkDeviceInfo.monitorMode()) {
                case NetworkDeviceInfo::MonitorModeMac:
                    macInfo = result.networkDeviceInfo.macAddressInfos().constFirst();
                    description = result.networkDeviceInfo.address().toString();
                    if (!macInfo.vendorName().isEmpty())
                        description += " - " + result.networkDeviceInfo.macAddressInfos().constFirst().vendorName();

                    break;
                case NetworkDeviceInfo::MonitorModeHostName:
                    description = result.networkDeviceInfo.address().toString();
                    break;
                case NetworkDeviceInfo::MonitorModeIp:
                    description = "Interface: " +  result.networkDeviceInfo.networkInterface().name();
                    break;
                }

                ThingDescriptor descriptor(everestConnectionThingClassId, title, description);
                qCInfo(dcEverest()) << "Discovered -->" << title << description;

                // Note: the network device info already provides the correct set of parameters in order to be used by the monitor
                // depending on the possibilities within this network. It is not recommended to fill in all information available.
                // Only the information available depending on the monitor mode are relevant for the monitor.
                ParamList params;
                params.append(Param(everestConnectionThingMacAddressParamTypeId, result.networkDeviceInfo.thingParamValueMacAddress()));
                params.append(Param(everestConnectionThingHostNameParamTypeId, result.networkDeviceInfo.thingParamValueHostName()));
                params.append(Param(everestConnectionThingAddressParamTypeId, result.networkDeviceInfo.thingParamValueAddress()));
                params.append(Param(everestConnectionThingPortParamTypeId, port));
                descriptor.setParams(params);

                // Let's check if we aleardy have a thing with those params
                bool thingExists = true;
                Thing *existingThing = nullptr;
                foreach (Thing *thing, myThings()) {
                    if (thing->thingClassId() != info->thingClassId())
                        continue;

                    foreach(const Param &param, params) {
                        if (param.value() != thing->paramValue(param.paramTypeId())) {
                            thingExists = false;
                            break;
                        }
                    }

                    // The params are equal, we already know this thing
                    if (thingExists)
                        existingThing = thing;
                }

                // Set the thing ID id we already have this device (for reconfiguration)
                if (existingThing)
                    descriptor.setThingId(existingThing->id());

                info->addThingDescriptor(descriptor);
            }

            // All discovery results processed, we are done
            info->finish(Thing::ThingErrorNoError);
        });

        jsonRpcDiscovery->start();
        return;
    }

    info->finish(Thing::ThingErrorUnsupportedFeature);
}

void IntegrationPluginEverest::setupThing(ThingSetupInfo *info)
{
    Thing *thing = info->thing();

    qCDebug(dcEverest()) << "Setting up" << thing << thing->params();

    if (thing->thingClassId() == everestMqttThingClassId) {

        QHostAddress address(thing->paramValue(everestMqttThingAddressParamTypeId).toString());
        MacAddress macAddress(thing->paramValue(everestMqttThingMacAddressParamTypeId).toString());
        QString hostName(thing->paramValue(everestMqttThingHostNameParamTypeId).toString());
        QString connector(thing->paramValue(everestMqttThingConnectorParamTypeId).toString());

        EverestMqttClient *everstClient = nullptr;

        foreach (EverestMqttClient *ec, m_everstMqttClients) {
            if (ec->monitor()->macAddress() == macAddress &&
                ec->monitor()->hostName() == hostName &&
                ec->monitor()->address() == address) {
                // We have already a client for this host
                qCDebug(dcEverest()) << "Using existing" << ec;
                everstClient = ec;
            }
        }

        if (!everstClient) {
            everstClient = new EverestMqttClient(this);
            everstClient->setMonitor(hardwareManager()->networkDeviceDiscovery()->registerMonitor(thing));
            m_everstMqttClients.append(everstClient);
            qCDebug(dcEverest()) << "Created new" << everstClient;
            everstClient->start();
        }

        everstClient->addThing(thing);
        m_thingClients.insert(thing, everstClient);
        info->finish(Thing::ThingErrorNoError);
        return;
    } else if (thing->thingClassId() == everestConnectionThingClassId) {

        quint16 port = thing->paramValue(everestConnectionThingPortParamTypeId).toUInt();

        EverestConnection *connection = nullptr;

        // Handle reconfigure
        if (m_everstConnections.contains(thing)) {
            connection = m_everstConnections.take(thing);
            hardwareManager()->networkDeviceDiscovery()->unregisterMonitor(connection->monitor());
            connection->deleteLater();
            connection = nullptr;
        }

        connection = new EverestConnection(port, this);
        connection->setMonitor(hardwareManager()->networkDeviceDiscovery()->registerMonitor(thing));
        m_everstConnections.insert(thing, connection);

        connect(connection, &EverestConnection::availableChanged, thing, [this, thing, connection](bool available){
            const quint64 generation = connection->property("rfidDiscoveryGeneration").toULongLong() + 1;
            connection->setProperty("rfidDiscoveryGeneration", generation);
            thing->setStateValue(everestConnectionConnectedStateTypeId, available);
            // Update connected state of child things
            foreach (Thing *child, myThings().filterByParentId(thing->id())) {
                child->setStateValue("connected", available);
            }
            updateRfidAvailability();

            if (available) {
                thing->setStateValue(everestConnectionApiVersionStateTypeId, connection->client()->apiVersion());

                const EverestJsonRpcClient::ChargerInfo chargerInfo = connection->client()->chargerInfo();
                foreach (Thing *child, myThings().filterByParentId(thing->id()).filterByThingClassId(everestChargerPceThingClassId)) {
                    child->setStateValue(everestChargerPceFirmwareVersionStateTypeId, chargerInfo.firmwareVersion);
                    if (child->paramValue(everestChargerPceThingSerialNumberParamTypeId).toString() != chargerInfo.serialNumber)
                        child->setParamValue(everestChargerPceThingSerialNumberParamTypeId, chargerInfo.serialNumber);
                }

                // Finish the bounded provider probe before choosing a new child's class.
                QPointer<Thing> guardedThing(thing);
                QPointer<EverestConnection> guardedConnection(connection);
                m_rfidProvider->probe([this, guardedThing, guardedConnection, generation](bool providerAvailable) {
                    if (!guardedThing || !guardedConnection || !guardedConnection->available()
                            || guardedConnection->property("rfidDiscoveryGeneration").toULongLong() != generation
                            || m_everstConnections.value(guardedThing) != guardedConnection)
                        return;
                    Thing *thing = guardedThing;
                    EverestConnection *connection = guardedConnection;
                    int localConnections = 0;
                    for (EverestConnection *candidate : m_everstConnections) {
                        const QString host = candidate->client()->serverUrl().host();
                        if (candidate->available() && (QHostAddress(host).isLoopback() || host.compare("localhost", Qt::CaseInsensitive) == 0))
                            ++localConnections;
                    }
                    const bool withRfid = providerAvailable && localConnections == 1
                            && everestRfidEligible(connection->client()->serverUrl(), connection->client()->evseInfos(),
                                    connection->client()->chargerInfo().vendor);
                    qCDebug(dcEverest()) << "RFID charger discovery:" << "provider" << providerAvailable
                                        << "local connections" << localConnections << "eligible" << withRfid
                                        << "vendor" << connection->client()->chargerInfo().vendor;

                    // Sync things with availabe EvseInfos from this connection

                    QList<int> indexList;
                    ThingDescriptors descriptors;
                    qCDebug(dcEverest()) << "The client is now available, synching things...";

                    // First check if we have a thing for each index, if not, create the thing for it
                    foreach (const EverestJsonRpcClient::EVSEInfo &evseInfo, connection->client()->evseInfos()) {

                        // Collect all EVSE index in onder to check later if we have a thing for a dissapeard index.
                        indexList.append(evseInfo.index);

                        // Check if we already have a child device for this index
                        bool alreadyAdded = false;
                        foreach (Thing *childThing, myThings().filterByParentId(thing->id())) {
                            if (childThing->paramValue("index").toInt() == evseInfo.index) {
                                qCDebug(dcEverest()) << "-> Found already added charger with index" << evseInfo.index;
                                alreadyAdded = true;
                                break;
                            }
                        }

                        if (!alreadyAdded) {
                            if (evseInfo.supportedEnergyTransferModes.contains(EverestJsonRpcClient::EnergyTransferModeDC)
                                || evseInfo.supportedEnergyTransferModes.contains(EverestJsonRpcClient::EnergyTransferModeDC_ACDP)
                                || evseInfo.supportedEnergyTransferModes.contains(EverestJsonRpcClient::EnergyTransferModeDC_ACDP_BPT)
                                || evseInfo.supportedEnergyTransferModes.contains(EverestJsonRpcClient::EnergyTransferModeDC_BPT)
                                || evseInfo.supportedEnergyTransferModes.contains(EverestJsonRpcClient::EnergyTransferModeDC_combo_core)
                                || evseInfo.supportedEnergyTransferModes.contains(EverestJsonRpcClient::EnergyTransferModeDC_core)
                                || evseInfo.supportedEnergyTransferModes.contains(EverestJsonRpcClient::EnergyTransferModeDC_extended)
                                || evseInfo.supportedEnergyTransferModes.contains(EverestJsonRpcClient::EnergyTransferModeDC_unique)) {

                                qCDebug(dcEverest()) << "-> Adding new discovered DC charger on" << connection->client()->serverUrl();
                                ThingDescriptor descriptor(everestChargerDcThingClassId, evseInfo.id, evseInfo.description, thing->id());
                                descriptor.setParams(ParamList() << Param(everestChargerDcThingIndexParamTypeId, evseInfo.index));
                                descriptors.append(descriptor);
                            } else if (withRfid && everestIsPceVendor(connection->client()->chargerInfo().vendor)) {
                                const EverestJsonRpcClient::ChargerInfo chargerInfo = connection->client()->chargerInfo();
                                const QString name = chargerInfo.model.isEmpty() ? evseInfo.id : chargerInfo.model;
                                qCDebug(dcEverest()) << "-> Adding new discovered PCE charger" << name << "on" << connection->client()->serverUrl();
                                ThingDescriptor descriptor(everestChargerPceThingClassId, name, evseInfo.description, thing->id());
                                descriptor.setParams(ParamList()
                                                     << Param(everestChargerPceThingIndexParamTypeId, evseInfo.index)
                                                     << Param(everestChargerPceThingSerialNumberParamTypeId, chargerInfo.serialNumber));
                                descriptors.append(descriptor);
                            } else {
                                // If not a DC charger, default to AC
                                qCDebug(dcEverest()) << "-> Adding new discovered AC charger on" << connection->client()->serverUrl();
                                ThingDescriptor descriptor(withRfid ? everestChargerAcRfidThingClassId : everestChargerAcThingClassId,
                                                           evseInfo.id, evseInfo.description, thing->id());
                                descriptor.setParams(ParamList() << Param(withRfid ? everestChargerAcRfidThingIndexParamTypeId : everestChargerAcThingIndexParamTypeId, evseInfo.index));
                                descriptors.append(descriptor);
                            }
                        }
                    }

                    // Check if we have things for an index which does not exist for this connection any more
                    QList<ThingId> thingIdsToRemove;
                    foreach (Thing *childThing, myThings().filterByParentId(thing->id())) {
                        int thingIndex = childThing->paramValue("index").toInt();
                        if (!indexList.contains(thingIndex)) {
                            qCDebug(dcEverest()) << "Removing thing" << childThing->name() << "because the index" << thingIndex << "does not exist any more on this connection.";
                            emit autoThingDisappeared(childThing->id());
                        }
                    }

                    if (!descriptors.isEmpty()) {
                        emit autoThingsAppeared(descriptors);
                    }
                });
            }
        });

        info->finish(Thing::ThingErrorNoError);

        connection->start();
        return;
    } else if (isAcThingClass(thing->thingClassId()) || thing->thingClassId() == everestChargerDcThingClassId) {

        Thing *parentThing = myThings().findById(thing->parentId());
        EverestConnection *connection = m_everstConnections.value(parentThing);
        if (!connection) {
            info->finish(Thing::ThingErrorHardwareNotAvailable);
            return;
        }

        if (thing->thingClassId() == everestChargerPceThingClassId && connection->available())
            thing->setStateValue(everestChargerPceFirmwareVersionStateTypeId, connection->client()->chargerInfo().firmwareVersion);

        info->finish(Thing::ThingErrorNoError);

        connection->addThing(thing);
        if (isRfidThingClass(thing->thingClassId())) {
            const QString configuredMode = thing->setting("accessMode").toString();
            thing->setStateValue("accessMode", configuredMode == QStringLiteral("rfid")
                                    ? QStringLiteral("rfid") : QStringLiteral("free"));
            connect(thing, &Thing::settingChanged, thing, [this, thing](const ParamTypeId &id, const QVariant &value) {
                if (thing->thingClass().settingsTypes().findById(id).name() != "accessMode"
                        || m_settingUpdates.contains(thing))
                    return;
                const QString mode = value.toString();
                const QString accepted = thing->stateValue("accessMode").toString();
                if ((mode == QStringLiteral("free") || mode == QStringLiteral("rfid"))
                        && canChangeAccessMode(thing)) {
                    applyAccessMode(thing, mode);
                } else {
                    qCWarning(dcEverest()) << "Rejecting access mode setting for" << thing << mode;
                    m_settingUpdates.insert(thing);
                    thing->setSettingValue("accessMode", accepted);
                    m_settingUpdates.remove(thing);
                }
            });
            if (configuredMode != QStringLiteral("free") && configuredMode != QStringLiteral("rfid")) {
                m_settingUpdates.insert(thing);
                thing->setSettingValue("accessMode", QStringLiteral("free"));
                m_settingUpdates.remove(thing);
            }
            connect(thing, &Thing::stateValueChanged, thing, [this, thing](const StateTypeId &stateTypeId, const QVariant &value) {
                const QString name = thing->thingClass().getStateType(stateTypeId).name();
                if (name == "connected" || name == "pluggedIn" || name == "rfidEnrollmentActive")
                    updateRfidAvailability();
                if (name != "authorizedUsername")
                    return;
                if (!value.toString().isEmpty())
                    m_hmiAuthorizedThings.insert(thing);
                else
                    m_hmiAuthorizedThings.remove(thing);
            });
            connect(connection->getEvse(thing), &EverestEvse::pluggedInChanged, thing,
                    [this, thing](bool pluggedIn) {
                if (!pluggedIn) {
                    m_hmiAuthorizedThings.remove(thing);
                    for (int i = m_hmiRequests.size() - 1; i >= 0; --i) {
                        if (m_hmiRequests.at(i).thing == thing && m_hmiRequests.at(i).indication == "AuthRequired")
                            m_hmiRequests.removeAt(i);
                    }
                } else if (thing->stateValue("accessMode").toString() == QStringLiteral("rfid")
                           && thing->stateValue("rfidAvailable").toBool() && !m_hmiAuthorizedThings.contains(thing)) {
                    enqueueHmiIndication(thing, "AuthRequired");
                }
                updateRfidAvailability();
            });
        }
        QTimer::singleShot(0, this, &IntegrationPluginEverest::updateRfidAvailability);
        return;
    }
}

void IntegrationPluginEverest::executeAction(ThingActionInfo *info)
{
    if (isRfidThingClass(info->thing()->thingClassId())) {
        ActionTypes actionTypes = info->thing()->thingClass().actionTypes();
        const ActionType actionType = actionTypes.findById(info->action().actionTypeId());
        if (actionType.name() == "accessMode") {
            const QString mode = info->action().paramValue(actionType.paramTypes().findByName("accessMode").id()).toString();
            if (mode != QStringLiteral("free") && mode != QStringLiteral("rfid")) {
                info->finish(Thing::ThingErrorInvalidParameter);
            } else if (info->thing()->stateValue("accessMode").toString() != mode
                       && !canChangeAccessMode(info->thing())) {
                info->finish(Thing::ThingErrorThingInUse);
            } else {
                applyAccessMode(info->thing(), mode);
                m_settingUpdates.insert(info->thing());
                info->thing()->setSettingValue("accessMode", mode);
                m_settingUpdates.remove(info->thing());
                info->finish(Thing::ThingErrorNoError);
            }
            return;
        }
        QString indication;
        if (actionType.name() == "rfidEnrollmentActive") {
            const bool active = info->action().paramValue(actionType.paramTypes().findByName("rfidEnrollmentActive").id()).toBool();
            if (active && !info->thing()->stateValue("rfidEnrollmentAvailable").toBool()) {
                info->finish(Thing::ThingErrorHardwareNotAvailable);
                return;
            }
            indication = active ? "TagEnrollmentActive" : "TagEnrollmentInactive";
        } else if (actionType.name() == "tagAccepted" || actionType.name() == "tagRejected") {
            if (info->thing()->stateValue("accessMode").toString() != QStringLiteral("rfid")) {
                info->finish(Thing::ThingErrorNoError);
                return;
            }
            indication = actionType.name() == "tagAccepted" ? "AuthAccepted" : "AuthRejected";
        }
        if (!indication.isEmpty()) {
            if (indication == "AuthAccepted" && !info->thing()->stateValue("authorizedUsername").toString().isEmpty()
                    && !info->thing()->stateValue("rfidEnrollmentActive").toBool())
                m_hmiAuthorizedThings.insert(info->thing());
            enqueueHmiIndication(info->thing(), indication, info);
            return;
        }
    }
    qCDebug(dcEverest()) << "Executing action for thing" << info->thing()
    << info->action().actionTypeId().toString() << info->action().params();

    if (info->thing()->thingClassId() == everestMqttThingClassId) {

        Thing *thing = info->thing();
        EverestMqttClient *everstClient = m_thingClients.value(thing);
        if (!everstClient) {
            qCWarning(dcEverest()) << "Failed to execute action. Unable to find everst client for" << thing;
            info->finish(Thing::ThingErrorHardwareFailure);
            return;
        }

        EverestMqtt *everest = everstClient->getEverest(thing);
        if (!everest) {
            qCWarning(dcEverest()) << "Failed to execute action. Unable to find everst for"
                                   << thing << "on" << everstClient;
            info->finish(Thing::ThingErrorHardwareFailure);
            return;
        }

        if (!thing->stateValue(everestMqttConnectedStateTypeId).toBool()) {
            info->finish(Thing::ThingErrorHardwareNotAvailable);
            return;
        }

        // All checks where good, let's execute the action
        if (info->action().actionTypeId() == everestMqttPowerActionTypeId) {
            bool power = info->action().paramValue(everestMqttPowerActionPowerParamTypeId).toBool();
            qCDebug(dcEverest()) << (power ? "Resume charging on" : "Pause charging on") << thing;
            everest->enableCharging(power);
            thing->setStateValue(everestMqttPowerStateTypeId, power);
            info->finish(Thing::ThingErrorNoError);
        } else if (info->action().actionTypeId() == everestMqttMaxChargingCurrentActionTypeId) {
            // Note: once we support phase switching, we cannot use the
            uint phaseCount = thing->stateValue(everestMqttDesiredPhaseCountStateTypeId).toUInt();
            double current = info->action().paramValue(everestMqttMaxChargingCurrentActionMaxChargingCurrentParamTypeId).toDouble();
            qCDebug(dcEverest()).nospace() << "Setting max charging current to " << current << "A (Phases: " << phaseCount << ") " << thing;
            everest->setMaxChargingCurrentAndPhaseCount(phaseCount, current);
            thing->setStateValue(everestMqttMaxChargingCurrentStateTypeId, current);
            info->finish(Thing::ThingErrorNoError);
        } else if (info->action().actionTypeId() == everestMqttDesiredPhaseCountActionTypeId) {
            uint phaseCount = info->action().paramValue(everestMqttDesiredPhaseCountActionDesiredPhaseCountParamTypeId).toUInt();
            double current = thing->stateValue(everestMqttMaxChargingCurrentStateTypeId).toDouble();
            qCDebug(dcEverest()).nospace() << "Setting desired phase count to " << phaseCount << " (" << current << "A) " << thing;
            everest->setMaxChargingCurrentAndPhaseCount(phaseCount, current);
            thing->setStateValue(everestMqttDesiredPhaseCountStateTypeId, phaseCount);
            info->finish(Thing::ThingErrorNoError);
        }

        return;
    } else if (isAcThingClass(info->thing()->thingClassId())) {
        Thing *thing = info->thing();
        Thing *parentThing = myThings().findById(thing->parentId());
        EverestConnection *connection = m_everstConnections.value(parentThing);
        if (!connection) {
            info->finish(Thing::ThingErrorHardwareNotAvailable);
            return;
        }

        if (!thing->stateValue(QStringLiteral("connected")).toBool()) {
            info->finish(Thing::ThingErrorHardwareNotAvailable);
            return;
        }

        EverestEvse *evse = connection->getEvse(thing);
        if (!evse) {
            info->finish(Thing::ThingErrorHardwareNotAvailable);
            return;
        }

        // Same action names across all AC thing classes, resolve by name
        ActionTypes actionTypes = thing->thingClass().actionTypes();
        const ActionType actionType = actionTypes.findById(info->action().actionTypeId());
        const QVariant actionValue = info->action().paramValue(actionType.paramTypes().findByName(actionType.name()).id());

        if (actionType.name() == "power") {
            bool power = actionValue.toBool();
            qCDebug(dcEverest()) << "Execute power action" << power;
            EverestJsonRpcReply *reply = evse->setChargingAllowed(power) ;
            connect(reply, &EverestJsonRpcReply::finished, reply, &EverestJsonRpcReply::deleteLater);
            connect(reply, &EverestJsonRpcReply::finished, this, [info, reply, power](){
                if (reply->error()) {
                    qCWarning(dcEverest()) << "Execute action reply finished with error" << reply->error();
                    info->finish(Thing::ThingErrorHardwareFailure);
                    return;
                }

                QVariantMap result = reply->response().value("result").toMap();
                EverestJsonRpcClient::ResponseError error = EverestJsonRpcClient::parseResponseError(result.value("error").toString());
                if (error) {
                    qCWarning(dcEverest()) << "Execute action reply finished with an error" << reply->method() << error;
                    info->finish(Thing::ThingErrorHardwareFailure);
                    return;
                }

                info->thing()->setStateValue(QStringLiteral("power"), power);
                info->finish(Thing::ThingErrorNoError);
            });
        } else if (actionType.name() == "maxChargingCurrent") {
            double current = actionValue.toDouble();
            qCDebug(dcEverest()) << "Execute action set max charging current" << current << "[A]";
            EverestJsonRpcReply *reply = evse->setACChargingCurrent(current) ;
            connect(reply, &EverestJsonRpcReply::finished, reply, &EverestJsonRpcReply::deleteLater);
            connect(reply, &EverestJsonRpcReply::finished, this, [info, reply, current](){
                if (reply->error()) {
                    qCWarning(dcEverest()) << "Execute action reply finished with error" << reply->error();
                    info->finish(Thing::ThingErrorHardwareFailure);
                    return;
                }

                QVariantMap result = reply->response().value("result").toMap();
                EverestJsonRpcClient::ResponseError error = EverestJsonRpcClient::parseResponseError(result.value("error").toString());
                if (error) {
                    qCWarning(dcEverest()) << "Execute action reply finished with an error" << reply->method() << error;
                    info->finish(Thing::ThingErrorHardwareFailure);
                    return;
                }

                info->thing()->setStateValue(QStringLiteral("maxChargingCurrent"), current);
                info->finish(Thing::ThingErrorNoError);
            });
        } else if (actionType.name() == "desiredPhaseCount") {
            int phaseCount = actionValue.toInt();
            qCDebug(dcEverest()) << "Execute action set phase count" << phaseCount;
            EverestJsonRpcReply *reply = evse->setACChargingPhaseCount(phaseCount);
            connect(reply, &EverestJsonRpcReply::finished, reply, &EverestJsonRpcReply::deleteLater);
            connect(reply, &EverestJsonRpcReply::finished, this, [info, reply, phaseCount](){
                if (reply->error()) {
                    qCWarning(dcEverest()) << "Execute action reply finished with error" << reply->error();
                    info->finish(Thing::ThingErrorHardwareFailure);
                    return;
                }

                QVariantMap result = reply->response().value("result").toMap();
                EverestJsonRpcClient::ResponseError error = EverestJsonRpcClient::parseResponseError(result.value("error").toString());
                if (error) {
                    qCWarning(dcEverest()) << "Execute action reply finished with an error" << reply->method() << error;
                    info->finish(Thing::ThingErrorHardwareFailure);
                    return;
                }
                info->thing()->setStateValue(QStringLiteral("desiredPhaseCount"), phaseCount);
                info->finish(Thing::ThingErrorNoError);
            });
        }

        return;
    }  else if (info->thing()->thingClassId() == everestChargerDcThingClassId) {
        Thing *thing = info->thing();
        Thing *parentThing = myThings().findById(thing->parentId());
        EverestConnection *connection = m_everstConnections.value(parentThing);
        if (!connection) {
            info->finish(Thing::ThingErrorHardwareNotAvailable);
            return;
        }

        if (!thing->stateValue(everestChargerDcConnectedStateTypeId).toBool()) {
            info->finish(Thing::ThingErrorHardwareNotAvailable);
            return;
        }

        EverestEvse *evse = connection->getEvse(thing);
        if (!evse) {
            info->finish(Thing::ThingErrorHardwareNotAvailable);
            return;
        }

        if (info->action().actionTypeId() == everestChargerDcPowerActionTypeId) {
            bool power = info->action().paramValue(everestChargerDcPowerActionPowerParamTypeId).toBool();
            qCDebug(dcEverest()) << "Execute power action" << power;
            EverestJsonRpcReply *reply = evse->setChargingAllowed(power) ;
            connect(reply, &EverestJsonRpcReply::finished, reply, &EverestJsonRpcReply::deleteLater);
            connect(reply, &EverestJsonRpcReply::finished, this, [info, reply, power](){
                if (reply->error()) {
                    qCWarning(dcEverest()) << "Execute action reply finished with error" << reply->error();
                    info->finish(Thing::ThingErrorHardwareFailure);
                    return;
                }

                QVariantMap result = reply->response().value("result").toMap();
                EverestJsonRpcClient::ResponseError error = EverestJsonRpcClient::parseResponseError(result.value("error").toString());
                if (error) {
                    qCWarning(dcEverest()) << "Execute action reply finished with an error" << reply->method() << error;
                    info->finish(Thing::ThingErrorHardwareFailure);
                    return;
                }

                qCDebug(dcEverest()) << "Execute power action finished successfully" << reply->method() << error;
                info->thing()->setStateValue(everestChargerDcPowerStateTypeId, power);
                info->finish(Thing::ThingErrorNoError);
            });
        } else if (info->action().actionTypeId() == everestChargerDcChargingPowerActionTypeId) {
            double chargingPower = info->action().paramValue(everestChargerDcChargingPowerActionChargingPowerParamTypeId).toDouble();
            qCDebug(dcEverest()) << "Execute action set max charging power" << chargingPower << "[W]";
            EverestJsonRpcReply *reply = evse->setDCChargingPower(chargingPower) ;
            connect(reply, &EverestJsonRpcReply::finished, reply, &EverestJsonRpcReply::deleteLater);
            connect(reply, &EverestJsonRpcReply::finished, this, [info, reply, chargingPower](){
                if (reply->error()) {
                    qCWarning(dcEverest()) << "Execute action reply finished with error" << reply->error();
                    info->finish(Thing::ThingErrorHardwareFailure);
                    return;
                }

                QVariantMap result = reply->response().value("result").toMap();
                EverestJsonRpcClient::ResponseError error = EverestJsonRpcClient::parseResponseError(result.value("error").toString());
                if (error) {
                    qCWarning(dcEverest()) << "Execute action reply finished with an error" << reply->method() << error;
                    info->finish(Thing::ThingErrorHardwareFailure);
                    return;
                }

                qCDebug(dcEverest()) << "Execute power set chargingn power finished successfully" << reply->method() << error;
                info->thing()->setStateValue(everestChargerDcChargingPowerStateTypeId, chargingPower);
                info->finish(Thing::ThingErrorNoError);
            });
        }

        return;
    }


    info->finish(Thing::ThingErrorNoError);
}

void IntegrationPluginEverest::thingRemoved(Thing *thing)
{
    m_hmiAuthorizedThings.remove(thing);
    m_modeGenerations.remove(thing);
    m_settingUpdates.remove(thing);
    qCDebug(dcEverest()) << "Remove thing" << thing;

    if (thing->thingClassId() == everestMqttThingClassId) {
        EverestMqttClient *everestClient = m_thingClients.take(thing);
        everestClient->removeThing(thing);
        if (everestClient->things().isEmpty()) {
            qCDebug(dcEverest()) << "Deleting" << everestClient << "since there is no thing left";
            // No more things related to this client, we can delete it
            m_everstMqttClients.removeAll(everestClient);

            // Unregister monitor
            if (everestClient->monitor())
                hardwareManager()->networkDeviceDiscovery()->unregisterMonitor(everestClient->monitor());

            everestClient->deleteLater();
        }
    } else if (thing->thingClassId() == everestConnectionThingClassId) {
        m_everstConnections.take(thing)->deleteLater();
    } else if (isAcThingClass(thing->thingClassId()) || thing->thingClassId() == everestChargerDcThingClassId) {
        Thing *parentThing = myThings().findById(thing->parentId());
        EverestConnection *connection = m_everstConnections.value(parentThing);
        if (!connection)
            return;

        connection->removeThing(thing);
    }
    QTimer::singleShot(0, this, &IntegrationPluginEverest::updateRfidAvailability);
}

Thing *IntegrationPluginEverest::rfidTarget() const
{
    Thing *target = nullptr;
    int localConnections = 0;
    for (auto it = m_everstConnections.constBegin(); it != m_everstConnections.constEnd(); ++it) {
        EverestConnection *connection = it.value();
        const QString host = connection->client()->serverUrl().host();
        if (!connection->available() || !(QHostAddress(host).isLoopback() || host.compare("localhost", Qt::CaseInsensitive) == 0))
            continue;
        if (++localConnections > 1)
            return nullptr;
        if (!everestRfidEligible(connection->client()->serverUrl(), connection->client()->evseInfos(),
                                    connection->client()->chargerInfo().vendor))
            continue;
        for (Thing *child : myThings().filterByParentId(it.key()->id())) {
            if (!isRfidThingClass(child->thingClassId())
                    || child->paramValue("index").toInt() != connection->client()->evseInfos().first().index)
                continue;
            if (target)
                return nullptr;
            target = child;
        }
    }
    return target;
}

void IntegrationPluginEverest::updateRfidAvailability()
{
    Thing *target = rfidTarget();
    for (Thing *thing : myThings()) {
        if (isRfidThingClass(thing->thingClassId())) {
            thing->setStateValue("rfidAvailable", thing == target && m_rfidProvider->ready());
            EverestConnection *connection = m_everstConnections.value(myThings().findById(thing->parentId()));
            EverestEvse *evse = connection ? connection->getEvse(thing) : nullptr;
            thing->setStateValue("rfidEnrollmentAvailable", thing == target && m_rfidProvider->ready()
                                 && thing->stateValue("connected").toBool() && evse && evse->statusKnown()
                                 && !evse->pluggedIn()
                                 && (thing->stateValue("accessMode").toString() == QStringLiteral("free")
                                     || thing->stateValue("accessMode").toString() == QStringLiteral("rfid")));
        }
    }
}

bool IntegrationPluginEverest::canChangeAccessMode(Thing *thing) const
{
    EverestConnection *connection = m_everstConnections.value(myThings().findById(thing->parentId()));
    EverestEvse *evse = connection ? connection->getEvse(thing) : nullptr;
    return evse && thing->stateValue("connected").toBool() && evse->statusKnown() && !evse->pluggedIn();
}

void IntegrationPluginEverest::applyAccessMode(Thing *thing, const QString &mode)
{
    if (thing->stateValue("accessMode").toString() == mode)
        return;
    ++m_modeGenerations[thing];
    m_hmiAuthorizedThings.remove(thing);
    QList<QPointer<ThingActionInfo>> canceledActions;
    for (int i = m_hmiRequests.size() - 1; i >= 0; --i) {
        if (m_hmiRequests.at(i).thing == thing) {
            canceledActions.append(m_hmiRequests.at(i).info);
            m_hmiRequests.removeAt(i);
        }
    }
    for (const QPointer<ThingActionInfo> &info : canceledActions) {
        if (info && !info->isFinished())
            info->finish(Thing::ThingErrorHardwareNotAvailable);
    }
    const bool enrollmentActive = thing->stateValue("rfidEnrollmentActive").toBool()
            || m_hmiActiveEnrollmentThing == thing;
    thing->setStateValue("rfidEnrollmentActive", false);
    thing->setStateValue("authorizedUsername", QString());
    thing->setStateValue("authorizedDisplayName", QString());
    thing->setStateValue("authorizedTagHash", QString());
    thing->setStateValue("accessMode", mode);
    updateRfidAvailability();
    if (enrollmentActive)
        enqueueHmiIndication(thing, "TagEnrollmentInactive");
}

void IntegrationPluginEverest::enqueueHmiIndication(Thing *thing, const QString &indication, ThingActionInfo *info)
{
    EverestConnection *connection = m_everstConnections.value(myThings().findById(thing->parentId()));
    m_hmiRequests.enqueue({thing, info, indication, info != nullptr, connection,
                          connection ? connection->property("rfidDiscoveryGeneration").toULongLong() : 0,
                          m_modeGenerations.value(thing)});
    processHmiIndications();
}

void IntegrationPluginEverest::processHmiIndications()
{
    if (m_hmiBusy || m_hmiRequests.isEmpty())
        return;
    const HmiRequest request = m_hmiRequests.dequeue();
    auto finish = [this, request](Thing::ThingError error) {
        if (request.info && !request.info->isFinished())
            request.info->finish(error);
        else if (error != Thing::ThingErrorNoError)
            qCWarning(dcEverest()) << "HMI indication failed:" << request.indication << error;
        if (request.indication == "TagEnrollmentActive")
            m_hmiActiveEnrollmentThing.clear();
        m_hmiBusy = false;
        QTimer::singleShot(0, this, &IntegrationPluginEverest::processHmiIndications);
    };
    m_hmiBusy = true;
    Thing *thing = request.thing;
    if (!thing || request.modeGeneration != m_modeGenerations.value(thing)
            || (request.action && (!request.info || request.info->isFinished())) || thing != rfidTarget()
            || !thing->stateValue("connected").toBool()) {
        finish(Thing::ThingErrorHardwareNotAvailable);
        return;
    }
    // A queued plug-in prompt may have become obsolete while another request ran.
    if (request.indication == "AuthRequired"
            && (thing->stateValue("accessMode").toString() != QStringLiteral("rfid")
                || !thing->stateValue("pluggedIn").toBool() || !thing->stateValue("rfidAvailable").toBool()
                || m_hmiAuthorizedThings.contains(thing))) {
        finish(Thing::ThingErrorNoError);
        return;
    }
    EverestConnection *connection = m_everstConnections.value(myThings().findById(thing->parentId()));
    if (!connection || !connection->available() || connection != request.connection
            || connection->property("rfidDiscoveryGeneration").toULongLong() != request.generation) {
        finish(Thing::ThingErrorHardwareNotAvailable);
        return;
    }
    EverestJsonRpcReply *reply = connection->client()->chargePointSetHmiIndication(request.indication);
    if (request.indication == "TagEnrollmentActive")
        m_hmiActiveEnrollmentThing = thing;
    // Destruction can happen without finished when the connection thing is removed.
    auto completed = QSharedPointer<bool>::create(false);
    connect(reply, &QObject::destroyed, this, [finish, completed]() {
        if (!*completed)
            finish(Thing::ThingErrorHardwareNotAvailable);
    });
    connect(reply, &EverestJsonRpcReply::finished, this, [this, request, reply, finish, completed]() {
        *completed = true;
        reply->deleteLater();
        if (reply->error() || reply->response().value("result").toMap().value("error").toString() != "NoError") {
            finish(Thing::ThingErrorHardwareFailure);
            return;
        }
        Thing *thing = request.thing;
        if (!thing || request.modeGeneration != m_modeGenerations.value(thing)
                || thing != rfidTarget() || !request.connection
                || request.connection->property("rfidDiscoveryGeneration").toULongLong() != request.generation) {
            finish(Thing::ThingErrorHardwareNotAvailable);
            return;
        }
        if (request.indication == "TagEnrollmentActive" || request.indication == "TagEnrollmentInactive") {
            thing->setStateValue("rfidEnrollmentActive", request.indication == "TagEnrollmentActive");
            updateRfidAvailability();
        }
        if (request.indication == "AuthRejected" && thing->stateValue("connected").toBool()
                && thing->stateValue("accessMode").toString() == QStringLiteral("rfid")
                && thing->stateValue("pluggedIn").toBool() && thing->stateValue("rfidAvailable").toBool()) {
            // Keep the follow-up ahead of subsequent actions, preserving HMI event order.
            HmiRequest followup = request;
            followup.indication = "AuthRequired";
            m_hmiRequests.prepend(followup);
            m_hmiBusy = false;
            processHmiIndications();
            return;
        }
        finish(Thing::ThingErrorNoError);
    });
}
