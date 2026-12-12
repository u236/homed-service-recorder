#include "database.h"
#include "logger.h"

void ItemObject::checkText(void)
{
    bool check;
    m_value.toDouble(&check);

    if (check || m_value == UNAVAILABLE_STRING)
        return;

    m_text = true;
}

bool ItemObject::checkValue(const QString &value)
{
    bool check;
    value.toDouble(&check);
    return m_text || check || value == UNAVAILABLE_STRING;
}

bool ItemObject::skip(qint64 timestamp, double value)
{
    if (timestamp < m_timestamp + m_debounce * 1000)
    {
        double check = m_value.toDouble();
        return !m_threshold || (check < value && check + m_threshold > value) || (check > value && check - m_threshold < value);
    }

    return false;
}

Database::Database(QSettings *config, QObject *parent) : QObject(parent), m_timer(new QTimer(this)), m_db(QSqlDatabase::addDatabase("QSQLITE", "db")), m_schema("main")
{
    QString data = config->value("database/data").toString();
    QSqlQuery query(m_db);

    m_db.setDatabaseName(config->value("database/file", "/opt/homed-recorder/homed-recorder.db").toString());
    m_days = static_cast <quint16> (config->value("database/days").toInt());
    m_daily = config->value("database/daily", true).toBool();
    m_debug = config->value("database/debug", false).toBool();
    m_trigger = {"action", "event", "scene"};

    if (!m_days)
        m_days = 7;

    if (!m_db.open())
    {
        logWarning << "Database open error";
        return;
    }

    logInfo << "Using database" << m_db.databaseName() << (data.isEmpty() ? QString("with %1 days purge interval").arg(m_days).toUtf8().constData() : "for configuration storage");

    if (!data.isEmpty())
    {
        if (!query.exec(QString("ATTACH DATABASE '%1' AS data").arg(data)))
        {
            logWarning << "Failed to attach database" << data << "for data storage";
            return;
        }

        logInfo << "Using database" << data << "for data storage" << QString("with %1 days purge interval").arg(m_days).toUtf8().constData();
        m_schema = "data";
    }

    query.exec("CREATE TABLE IF NOT EXISTS main.item (id INTEGER PRIMARY KEY AUTOINCREMENT, endpoint TEXT NOT NULL, property TEXT NOT NULL, debounce INTEGER NOT NULL, threshold REAL NOT NULL)");
    query.exec(QString("CREATE TABLE IF NOT EXISTS %1.data (id INTEGER PRIMARY KEY AUTOINCREMENT, item_id INTEGER NOT NULL, timestamp INTEGER NOT NULL, value TEXT NOT NULL)").arg(m_schema));
    query.exec(QString("CREATE TABLE IF NOT EXISTS %1.hour (id INTEGER PRIMARY KEY AUTOINCREMENT, item_id INTEGER NOT NULL, timestamp INTEGER NOT NULL, avg REAL NOT NULL, min REAL NOT NULL, max REAL NOT NULL)").arg(m_schema));
    query.exec("CREATE UNIQUE INDEX main.item_index ON item (endpoint, property)");

    query.exec(QString("SELECT item.*, data.timestamp, data.value FROM main.item LEFT JOIN %1.data ON data.id = (SELECT id FROM %1.data WHERE item_id = item.id ORDER BY id DESC LIMIT 1)").arg(m_schema));

    while (query.next())
    {
        Item item(new ItemObject(static_cast <quint32> (query.value(0).toInt()), query.value(1).toString(), query.value(2).toString(), static_cast <quint32> (query.value(3).toInt()), query.value(4).toDouble()));

        if (!query.value(5).isNull())
        {
            item->setTimestamp(query.value(5).toLongLong());
            item->setValue(query.value(6).toString());
            item->checkText();
        }

        m_items.insert(QString("%1/%2").arg(item->endpoint(), item->property()), item);
    }

    connect(m_timer, &QTimer::timeout, this, &Database::update);
    m_timer->start(1000);
}

Database::~Database(void)
{
    m_db.close();
    m_db = QSqlDatabase();
    QSqlDatabase::removeDatabase("db");
}

bool Database::updateItem(const QString &endpoint, const QString &property, quint32 debounce, double threshold)
{
    QString key = QString("%1/%2").arg(endpoint, property);
    QSqlQuery query(m_db);

    if (m_items.contains(key))
    {
        const Item &item = m_items.value(key);

        if (!query.exec(QString("UPDATE main.item SET debounce = %1, threshold = %2 WHERE id = %3").arg(debounce).arg(threshold).arg(item->id())))
            return false;

        item->setDebounce(debounce);
        item->setThreshold(threshold);
    }
    else
    {
        if (!query.exec(QString("INSERT INTO main.item (endpoint, property, debounce, threshold) VALUES ('%1', '%2', %3, %4)").arg(sqlSafe(endpoint), sqlSafe(property)).arg(debounce).arg(threshold)))
            return false;

        m_items.insert(key, Item(new ItemObject(query.lastInsertId().toInt(), endpoint, property, debounce, threshold)));
        emit itemAdded(m_items.value(key));
    }

    return true;
}

bool Database::removeItem(const QString &endpoint, const QString &property)
{
    auto it = m_items.find(QString("%1/%2").arg(endpoint, property));
    QSqlQuery query(m_db);

    if (it == m_items.end() || !query.exec(QString("DELETE FROM main.item WHERE id = %1").arg(it.value()->id())))
        return false;

    query.exec(QString("DELETE FROM %1.data WHERE item_id = %2").arg(m_schema).arg(it.value()->id()));
    query.exec(QString("DELETE FROM %1.hour WHERE item_id = %2").arg(m_schema).arg(it.value()->id()));

    m_items.erase(it);
    return true;
}

void Database::insertData(const Item &item, const QString &value)
{
    qint64 timestamp = QDateTime::currentMSecsSinceEpoch();
    bool check = !item->text() && (item->value().isEmpty() || item->value() == UNAVAILABLE_STRING);

    if (item->timestamp() > timestamp || (item->value() == value && !m_trigger.contains(item->property().split('_').value(0))) || (value != UNAVAILABLE_STRING && item->value() != UNAVAILABLE_STRING && item->skip(timestamp, value.toDouble())))
    {
        if (m_debug)
            logInfo << "Endpoint" << item->endpoint() << "property" << item->property() << "value" << value << "ignored";

        return;
    }

    m_dataQueue.enqueue({item->id(), timestamp, value});

    if (m_debug)
        logInfo << "Endpoint" << item->endpoint() << "property" << item->property() << "value" << value << "record enqueued";

    item->setTimestamp(timestamp);
    item->setValue(value);

    if (!check)
        return;

    item->checkText();

    if (!item->text())
        return;

    emit publishItems();
}

void Database::getData(const Item &item, qint64 start, qint64 end, bool change, bool &daily, QList <DataRecord> &dataList, QList <HourRecord> &hourList)
{
    qint64 days = (QDateTime::currentMSecsSinceEpoch() - start) / 86400000, last = 0;
    QSqlQuery query(m_db);
    QString queryString;
    bool check = false;

    daily = m_daily && start && days >= 90;

    if (start && (item->text() || (m_days >= days && !change && !daily)))
    {
        queryString = QString("SELECT timestamp, value FROM %1.data WHERE item_id = %2").arg(m_schema).arg(item->id());
        query.exec(QString(queryString).append(" AND timestamp <= %1 ORDER BY id DESC LIMIT 1").arg(start));

        if (query.first() && item->checkValue(query.value(1).toString()))
            dataList.append({item->id(), query.value(0).toLongLong(), query.value(1).toString()});

        check = true;
    }
    else
        queryString = QString("SELECT %1 FROM %2.hour WHERE item_id = %3").arg(daily ? QString("((timestamp - 1 + %1) / 86400000 + 1) * 86400000 - %1, AVG(avg), MIN(min), MAX(max)").arg(QDateTime::currentDateTime().offsetFromUtc() * 1000) : "timestamp, avg, min, max", m_schema).arg(item->id());

    if (start)
        queryString.append(QString(" AND timestamp > %1").arg(start));

    if (end)
        queryString.append(QString(" AND timestamp <= %1").arg(end));

    if (daily)
        queryString.append(" GROUP BY 1");

    query.exec(queryString);

    while (query.next())
    {
        qint64 timestamp = query.value(0).toLongLong();

        if (last > timestamp || (check && !item->checkValue(query.value(1).toString())))
            continue;

        if (check)
            dataList.append({item->id(), query.value(0).toLongLong(), query.value(1).toString()});
        else
            hourList.append({item->id(), query.value(0).toLongLong(), query.value(1).toString(), query.value(2).toString(), query.value(3).toString()});

        last = timestamp;
    }
}

void Database::update(void)
{
    qint64 timestamp = QDateTime::currentSecsSinceEpoch(), start = QDateTime::currentMSecsSinceEpoch();
    QSqlQuery query(m_db);

    query.exec("BEGIN TRANSACTION");

    while (!m_dataQueue.isEmpty())
    {
        DataRecord record = m_dataQueue.dequeue();
        query.exec(QString("INSERT INTO %1.data (item_id, timestamp, value) VALUES (%2, %3, '%4')").arg(m_schema).arg(record.id).arg(record.timestamp).arg(sqlSafe(record.value)));
    }

    query.exec("COMMIT");

    if (timestamp % 3600)
        return;

    query.exec(QString("SELECT count(*) from %1.data").arg(m_schema));

    if (query.first() && query.value(0).toInt() > DATA_INDEX_LIMIT)
    {
        query.exec(QString("CREATE INDEX %1.data_index ON data (item_id, timestamp)").arg(m_schema));
        query.exec(QString("REINDEX %1.data").arg(m_schema));
    }

    query.exec(QString("SELECT item.id, AVG(data.value), MIN(CAST(data.value AS REAL)), MAX(CAST(data.value AS REAL)) FROM main.item LEFT JOIN %1.data ON data.item_id = item.id AND data.timestamp > %2 AND CAST(data.value AS REAL) = data.value GROUP by item.id").arg(m_schema).arg((timestamp - 3600) * 1000));

    while (query.next())
    {
        quint32 id = static_cast <quint32> (query.value(0).toInt());

        if (query.value(1).type() != QVariant::Double)
        {
            QSqlQuery query(QString("SELECT value FROM %1.data WHERE item_id = %2 ORDER BY id DESC limit 1").arg(m_schema).arg(id), m_db);

            if (!query.first() || query.value(0).toString() == UNAVAILABLE_STRING)
                continue;

            query.exec(QString("SELECT avg, min, max FROM %1.hour WHERE item_id = %2 ORDER BY id DESC limit 1").arg(m_schema).arg(id));

            if (query.first())
                m_hourQueue.enqueue({id, timestamp * 1000, query.value(0).toString(), query.value(1).toString(), query.value(2).toString()});

            continue;
        }

        m_hourQueue.enqueue({id, timestamp * 1000, query.value(1).toString(), query.value(2).toString(), query.value(3).toString()});
    }

    query.exec("BEGIN TRANSACTION");

    while (!m_hourQueue.isEmpty())
    {
        const HourRecord &record = m_hourQueue.dequeue();
        query.exec(QString("INSERT INTO %1.hour (item_id, timestamp, avg, min, max) VALUES (%2, %3, %4, %5, %6)").arg(m_schema).arg(record.id).arg(record.timestamp).arg(record.avg, record.min, record.max));
    }

    query.exec("COMMIT");
    logInfo << "Hour data stored in" << QDateTime::currentMSecsSinceEpoch() - start << "ms";

    if (QDateTime::currentDateTime().time().hour())
        return;

    query.exec(QString("DELETE FROM %1.data WHERE timestamp < %2 AND ID NOT IN (SELECT MAX(id) FROM %1.data WHERE timestamp < %2 GROUP BY item_id)").arg(m_schema).arg((timestamp - m_days * 86400) * 1000));
    query.exec(QString("VACUUM %1").arg(m_schema));
}
