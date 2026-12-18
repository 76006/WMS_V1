ALTER TABLE warehouses ADD COLUMN issue_department TEXT NOT NULL DEFAULT ''
    CHECK (issue_department IN ('','SCLL','SHLL','YFLL','QTLL'));
INSERT INTO schema_migrations(version) VALUES (27);
