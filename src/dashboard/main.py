# import outlines
import os
from openai import OpenAI
from fastapi import FastAPI
from pydantic import BaseModel
from dotenv import load_dotenv

load_dotenv()
OPENAI_URL = os.getenv("OPENAI_URL")
MODEL = os.getenv("MODEL")
API_KEY = os.getenv("API_KEY")

ai_client = OpenAI(
        base_url=OPENAI_URL,
        # model=MODEL,
        api_key=API_KEY,
        )

app = FastAPI()

class GyroData(BaseModel):
    accel_x: float
    accel_y: float
    accel_z: float
    angle_x: float
    angle_y: float
    angle_z: float

class SensorData(BaseModel):
    rpm:    int
    temp:   float # in celsius
    current:float
    dust:   int
    gyro:   GyroData

class DecisionData(BaseModel):
    pwm:    int # [0, 255]

mock_sensor_data = SensorData(
        rpm=72700,
        temp=45.0,
        current=1.7,
        dust=12,
        gyro=GyroData(
            accel_x=0.2,
            accel_y=0.2,
            accel_z=0.2,
            angle_x=0.2,
            angle_y=0.2,
            angle_z=0.2,
            )
        )

@app.get("/data")
async def read_data():
    # Data: Json
    return mock_sensor_data

@app.post("/data")
async def write_data(data: SensorData):
    return {"status": "ok", "echo": data}

@app.get("/decision")
async def get_decision():
    # print("format: ", DecisionData.model_json_schema())
    given_data = mock_sensor_data.model_dump_json()
    print(given_data)
    response = ai_client.responses.parse(
            input=[
                {"role": "system", "content": "Change the PWM of a fan controller according to the sensor data of the user."},
                { "role": "user", "content": given_data, },
                ],
            model=MODEL,
            text_format=DecisionData,
            )

    # mock_decision = DecisionData(pwm=100)
    mock_decision = response.output_parsed
    return mock_decision

@app.get("/health")
async def health():
    return {"message": "ok"}
