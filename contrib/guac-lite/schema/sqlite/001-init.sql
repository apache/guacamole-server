-- Licensed to the Apache Software Foundation (ASF) under one
-- or more contributor license agreements.  See the NOTICE file
-- distributed with this work for additional information
-- regarding copyright ownership.  The ASF licenses this file
-- to you under the Apache License, Version 2.0 (the
-- "License"); you may not use this file except in compliance
-- with the License.  You may obtain a copy of the License at
--
--   http://www.apache.org/licenses/LICENSE-2.0
--
-- Unless required by applicable law or agreed to in writing,
-- software distributed under the License is distributed on an
-- "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
-- KIND, either express or implied.  See the License for the
-- specific language governing permissions and limitations
-- under the License.

PRAGMA foreign_keys = ON;

CREATE TABLE guac_lite_schema (
    version INTEGER PRIMARY KEY,
    applied_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP
);
INSERT INTO guac_lite_schema (version) VALUES (1);

CREATE TABLE guacamole_entity (
    entity_id INTEGER PRIMARY KEY AUTOINCREMENT,
    name TEXT NOT NULL,
    type TEXT NOT NULL CHECK (type IN ('USER', 'USER_GROUP')),
    UNIQUE (type, name)
);

CREATE TABLE guacamole_user (
    user_id INTEGER PRIMARY KEY AUTOINCREMENT,
    entity_id INTEGER NOT NULL UNIQUE REFERENCES guacamole_entity(entity_id) ON DELETE CASCADE,
    password_hash BLOB NOT NULL,
    password_salt BLOB,
    password_date TEXT NOT NULL,
    disabled INTEGER NOT NULL DEFAULT 0 CHECK (disabled IN (0, 1)),
    expired INTEGER NOT NULL DEFAULT 0 CHECK (expired IN (0, 1)),
    access_window_start TEXT,
    access_window_end TEXT,
    valid_from TEXT,
    valid_until TEXT,
    timezone TEXT,
    full_name TEXT,
    email_address TEXT,
    organization TEXT,
    organizational_role TEXT
);

CREATE TABLE guacamole_user_group (
    user_group_id INTEGER PRIMARY KEY AUTOINCREMENT,
    entity_id INTEGER NOT NULL UNIQUE REFERENCES guacamole_entity(entity_id) ON DELETE CASCADE,
    disabled INTEGER NOT NULL DEFAULT 0 CHECK (disabled IN (0, 1))
);

CREATE TABLE guacamole_connection_group (
    connection_group_id INTEGER PRIMARY KEY AUTOINCREMENT,
    parent_id INTEGER REFERENCES guacamole_connection_group(connection_group_id) ON DELETE CASCADE,
    connection_group_name TEXT NOT NULL,
    type TEXT NOT NULL DEFAULT 'ORGANIZATIONAL'
        CHECK (type IN ('ORGANIZATIONAL', 'BALANCING')),
    max_connections INTEGER,
    max_connections_per_user INTEGER,
    enable_session_affinity INTEGER NOT NULL DEFAULT 0
        CHECK (enable_session_affinity IN (0, 1)),
    UNIQUE (connection_group_name, parent_id)
);

CREATE TABLE guacamole_connection (
    connection_id INTEGER PRIMARY KEY AUTOINCREMENT,
    connection_name TEXT NOT NULL,
    parent_id INTEGER REFERENCES guacamole_connection_group(connection_group_id) ON DELETE CASCADE,
    protocol TEXT NOT NULL,
    max_connections INTEGER,
    max_connections_per_user INTEGER,
    connection_weight INTEGER,
    failover_only INTEGER NOT NULL DEFAULT 0 CHECK (failover_only IN (0, 1)),
    proxy_port INTEGER,
    proxy_hostname TEXT,
    proxy_encryption_method TEXT CHECK (
        proxy_encryption_method IS NULL OR proxy_encryption_method IN ('NONE', 'SSL')
    ),
    UNIQUE (connection_name, parent_id)
);

CREATE TABLE guacamole_sharing_profile (
    sharing_profile_id INTEGER PRIMARY KEY AUTOINCREMENT,
    sharing_profile_name TEXT NOT NULL,
    primary_connection_id INTEGER NOT NULL
        REFERENCES guacamole_connection(connection_id) ON DELETE CASCADE,
    UNIQUE (sharing_profile_name, primary_connection_id)
);

CREATE TABLE guacamole_connection_history (
    history_id INTEGER PRIMARY KEY AUTOINCREMENT,
    user_id INTEGER REFERENCES guacamole_user(user_id) ON DELETE SET NULL,
    username TEXT NOT NULL,
    remote_host TEXT,
    connection_id INTEGER REFERENCES guacamole_connection(connection_id) ON DELETE SET NULL,
    connection_name TEXT NOT NULL,
    sharing_profile_id INTEGER
        REFERENCES guacamole_sharing_profile(sharing_profile_id) ON DELETE SET NULL,
    sharing_profile_name TEXT,
    start_date TEXT NOT NULL,
    end_date TEXT
);

CREATE TABLE guacamole_user_history (
    history_id INTEGER PRIMARY KEY AUTOINCREMENT,
    user_id INTEGER REFERENCES guacamole_user(user_id) ON DELETE SET NULL,
    username TEXT NOT NULL,
    remote_host TEXT,
    start_date TEXT NOT NULL,
    end_date TEXT
);

CREATE TABLE guacamole_user_password_history (
    password_history_id INTEGER PRIMARY KEY AUTOINCREMENT,
    user_id INTEGER NOT NULL REFERENCES guacamole_user(user_id) ON DELETE CASCADE,
    password_hash BLOB NOT NULL,
    password_salt BLOB,
    password_date TEXT NOT NULL
);

CREATE TABLE guacamole_connection_parameter (
    connection_id INTEGER NOT NULL REFERENCES guacamole_connection(connection_id) ON DELETE CASCADE,
    parameter_name TEXT NOT NULL,
    parameter_value TEXT NOT NULL,
    PRIMARY KEY (connection_id, parameter_name)
);

CREATE TABLE guacamole_connection_attribute (
    connection_id INTEGER NOT NULL REFERENCES guacamole_connection(connection_id) ON DELETE CASCADE,
    attribute_name TEXT NOT NULL,
    attribute_value TEXT NOT NULL,
    PRIMARY KEY (connection_id, attribute_name)
);

CREATE TABLE guacamole_connection_group_attribute (
    connection_group_id INTEGER NOT NULL
        REFERENCES guacamole_connection_group(connection_group_id) ON DELETE CASCADE,
    attribute_name TEXT NOT NULL,
    attribute_value TEXT NOT NULL,
    PRIMARY KEY (connection_group_id, attribute_name)
);

CREATE TABLE guacamole_user_attribute (
    user_id INTEGER NOT NULL REFERENCES guacamole_user(user_id) ON DELETE CASCADE,
    attribute_name TEXT NOT NULL,
    attribute_value TEXT NOT NULL,
    PRIMARY KEY (user_id, attribute_name)
);

CREATE TABLE guacamole_user_group_attribute (
    user_group_id INTEGER NOT NULL REFERENCES guacamole_user_group(user_group_id) ON DELETE CASCADE,
    attribute_name TEXT NOT NULL,
    attribute_value TEXT NOT NULL,
    PRIMARY KEY (user_group_id, attribute_name)
);

CREATE TABLE guacamole_sharing_profile_parameter (
    sharing_profile_id INTEGER NOT NULL
        REFERENCES guacamole_sharing_profile(sharing_profile_id) ON DELETE CASCADE,
    parameter_name TEXT NOT NULL,
    parameter_value TEXT NOT NULL,
    PRIMARY KEY (sharing_profile_id, parameter_name)
);

CREATE TABLE guacamole_sharing_profile_attribute (
    sharing_profile_id INTEGER NOT NULL
        REFERENCES guacamole_sharing_profile(sharing_profile_id) ON DELETE CASCADE,
    attribute_name TEXT NOT NULL,
    attribute_value TEXT NOT NULL,
    PRIMARY KEY (sharing_profile_id, attribute_name)
);

CREATE TABLE guacamole_system_permission (
    entity_id INTEGER NOT NULL REFERENCES guacamole_entity(entity_id) ON DELETE CASCADE,
    permission TEXT NOT NULL CHECK (permission IN (
        'CREATE_CONNECTION', 'CREATE_CONNECTION_GROUP', 'CREATE_SHARING_PROFILE',
        'CREATE_USER', 'CREATE_USER_GROUP', 'AUDIT', 'ADMINISTER'
    )),
    PRIMARY KEY (entity_id, permission)
);

CREATE TABLE guacamole_connection_permission (
    entity_id INTEGER NOT NULL REFERENCES guacamole_entity(entity_id) ON DELETE CASCADE,
    connection_id INTEGER NOT NULL REFERENCES guacamole_connection(connection_id) ON DELETE CASCADE,
    permission TEXT NOT NULL CHECK (permission IN ('READ', 'UPDATE', 'DELETE', 'ADMINISTER')),
    PRIMARY KEY (entity_id, connection_id, permission)
);

CREATE TABLE guacamole_connection_group_permission (
    entity_id INTEGER NOT NULL REFERENCES guacamole_entity(entity_id) ON DELETE CASCADE,
    connection_group_id INTEGER NOT NULL
        REFERENCES guacamole_connection_group(connection_group_id) ON DELETE CASCADE,
    permission TEXT NOT NULL CHECK (permission IN ('READ', 'UPDATE', 'DELETE', 'ADMINISTER')),
    PRIMARY KEY (entity_id, connection_group_id, permission)
);

CREATE TABLE guacamole_sharing_profile_permission (
    entity_id INTEGER NOT NULL REFERENCES guacamole_entity(entity_id) ON DELETE CASCADE,
    sharing_profile_id INTEGER NOT NULL
        REFERENCES guacamole_sharing_profile(sharing_profile_id) ON DELETE CASCADE,
    permission TEXT NOT NULL CHECK (permission IN ('READ', 'UPDATE', 'DELETE', 'ADMINISTER')),
    PRIMARY KEY (entity_id, sharing_profile_id, permission)
);

CREATE TABLE guacamole_user_permission (
    entity_id INTEGER NOT NULL REFERENCES guacamole_entity(entity_id) ON DELETE CASCADE,
    affected_user_id INTEGER NOT NULL REFERENCES guacamole_user(user_id) ON DELETE CASCADE,
    permission TEXT NOT NULL CHECK (permission IN ('READ', 'UPDATE', 'DELETE', 'ADMINISTER')),
    PRIMARY KEY (entity_id, affected_user_id, permission)
);

CREATE TABLE guacamole_user_group_permission (
    entity_id INTEGER NOT NULL REFERENCES guacamole_entity(entity_id) ON DELETE CASCADE,
    affected_user_group_id INTEGER NOT NULL
        REFERENCES guacamole_user_group(user_group_id) ON DELETE CASCADE,
    permission TEXT NOT NULL CHECK (permission IN ('READ', 'UPDATE', 'DELETE', 'ADMINISTER')),
    PRIMARY KEY (entity_id, affected_user_group_id, permission)
);

CREATE TABLE guacamole_user_group_member (
    user_group_id INTEGER NOT NULL REFERENCES guacamole_user_group(user_group_id) ON DELETE CASCADE,
    member_entity_id INTEGER NOT NULL REFERENCES guacamole_entity(entity_id) ON DELETE CASCADE,
    PRIMARY KEY (user_group_id, member_entity_id)
);

CREATE INDEX guacamole_connection_history_user_id
    ON guacamole_connection_history(user_id);
CREATE INDEX guacamole_connection_history_connection_id
    ON guacamole_connection_history(connection_id);
CREATE INDEX guacamole_connection_history_start_date
    ON guacamole_connection_history(start_date);
CREATE INDEX guacamole_user_history_user_id ON guacamole_user_history(user_id);
CREATE INDEX guacamole_user_history_start_date ON guacamole_user_history(start_date);
CREATE INDEX guacamole_connection_parent_id ON guacamole_connection(parent_id);
CREATE INDEX guacamole_connection_group_parent_id ON guacamole_connection_group(parent_id);
CREATE INDEX guacamole_user_group_member_entity_id
    ON guacamole_user_group_member(member_entity_id);
