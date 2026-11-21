-- A tour of the SQL shell over the example employees and departments, run from the repository root.
DROP DATABASE IF EXISTS company;
CREATE DATABASE company;
USE company;
CREATE TABLE employees FROM 'examples/data/employees.csv';
CREATE TABLE departments FROM 'examples/data/departments.csv';
DESCRIBE employees;
SELECT name, salary FROM employees WHERE salary >= 90 ORDER BY salary DESC;
SELECT e.name, d.floor FROM employees e LEFT JOIN departments d ON e.dept = d.dept ORDER BY e.name;
SELECT dept, COUNT(*) AS people, AVG(salary) AS mean_salary FROM employees GROUP BY dept ORDER BY dept;
SELECT name FROM employees WHERE dept IN (SELECT dept FROM departments WHERE floor > 1) ORDER BY name;
CREATE TABLE reviews (id INTEGER PRIMARY KEY, score INTEGER NOT NULL);
INSERT INTO reviews VALUES (1, 4), (3, 5), (5, 3);
SELECT e.name, r.score, CASE WHEN r.score >= 4 THEN 'strong' ELSE 'steady' END AS rating
  FROM employees e JOIN reviews r ON e.id = r.id ORDER BY r.score DESC;
UPDATE employees SET salary = salary + 10 WHERE dept = 'ops';
DELETE FROM employees WHERE salary IS NULL;
SELECT * FROM employees ORDER BY id;
