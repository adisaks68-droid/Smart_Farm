# Smart Farm — Node C
1. แตก ZIP แล้วอัปโหลดไฟล์ทั้งหมด (รวม templates และ render.yaml) ไป GitHub repository แบบ private
2. Render > New > Blueprint > เลือก repository > Deploy (หรือ Web Service ใช้ build/start command ใน render.yaml)
3. Environment: API_TOKEN และ DASHBOARD_PASSWORD จะถูกสร้างจาก Blueprint; หากสร้าง Web Service เองให้สร้างสองค่าด้วยตนเอง
4. เปิด URL ของ Render และล็อกอิน admin ด้วย DASHBOARD_PASSWORD
5. Node C: API_URL = https://<service>.onrender.com/api/node/sync; API_TOKEN = ค่าเดียวกับ Render; ตั้ง ROOT_CA เป็น PEM ของ CA ที่เชื่อถือได้สำหรับ HTTPS และตั้ง Wi-Fi 2.4 GHz channel 6
6. รอ CLOUD ONLINE และเลือก WEB ที่สวิตช์จริงก่อนกดเปิด/ปิด

ข้อจำกัด: ใช้ RAM และ worker เดียวเท่านั้น; restart หรือขาด sync เกิน 7 วินาทีจะล้างคำสั่งเมื่อเชื่อมใหม่. คำสั่ง OPEN ต่ออายุขณะ sync ปกติจนกดปิด/เปลี่ยนโหมด/ไม่ปลอดภัย; Node C มี lease 10 วินาที. Render free อาจพักบริการ. ประวัติเป็นคำขอ ไม่ใช่การยืนยัน; สถานะจริงอ่านจาก REPORT. DHT11/Auto ยังไม่รองรับใน firmware นี้. ทดสอบกับโหลดที่ปลอดภัยก่อนใช้งานจริง. ไม่ใส่ token หรือรหัสผ่านใน GitHub.
