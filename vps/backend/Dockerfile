FROM python:3.12-slim

WORKDIR /app

# psycopg2-binary needs no build tools; keep the image small.
COPY requirements.txt .
RUN pip install --no-cache-dir -r requirements.txt

COPY app ./app

EXPOSE 8000

CMD ["uvicorn", "app.main:app", "--host", "0.0.0.0", "--port", "8000"]
