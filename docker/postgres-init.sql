CREATE TABLE products (
    id BIGINT PRIMARY KEY,
    name TEXT NOT NULL,
    price NUMERIC(10, 2) NOT NULL,
    in_stock BOOLEAN NOT NULL DEFAULT true
);

INSERT INTO products (id, name, price, in_stock) VALUES
    (1, 'DuckDB mug', 15.00, true),
    (2, 'OData guide', 9.50, true),
    (3, 'Extension sticker', 2.00, false);

CREATE TABLE customers (
    id BIGINT PRIMARY KEY,
    name TEXT NOT NULL
);

CREATE TABLE orders (
    id BIGINT PRIMARY KEY,
    customer_id BIGINT NOT NULL REFERENCES customers(id),
    amount NUMERIC NOT NULL
);

INSERT INTO customers (id, name) VALUES
    (1, 'Alice'),
    (2, 'Bob'),
    (3, 'Charlie');

INSERT INTO orders (id, customer_id, amount) VALUES
    (1, 1, 25.00),
    (2, 2, 15.50),
    (3, 3, 42.75);
