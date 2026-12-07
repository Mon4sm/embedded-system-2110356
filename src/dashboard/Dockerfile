FROM python:3.12-slim-bookworm

ENV PYTHONDONTWRITEBYTECODE=1 PYTHONUNBUFFERED=1
WORKDIR /app

RUN apt-get update && apt-get install -y --no-install-recommends libpq5 \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --system --no-create-home app
COPY requirements.txt .
RUN pip install --no-cache-dir -r requirements.txt

COPY main.py passwords.py index.html dashboard/
COPY static/ dashboard/static/
COPY database/cluster_telemetry.sql dashboard/

USER app
EXPOSE 8080
CMD ["python", "-m", "uvicorn", "dashboard.main:app", "--host", "0.0.0.0", "--port", "8080"]
