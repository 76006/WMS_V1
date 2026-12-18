ALTER TABLE inspection_result_items
    ADD COLUMN refund_quantity NUMERIC
        CHECK (refund_quantity >= 0 AND refund_quantity <= unqualified_quantity);

ALTER TABLE inspection_notice_items
    ADD COLUMN refund_quantity NUMERIC NOT NULL DEFAULT 0
        CHECK (refund_quantity >= 0);

INSERT INTO schema_migrations(version) VALUES (28);
