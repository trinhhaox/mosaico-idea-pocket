# Pocket + Muse AI

![Muse AI on ESP-Mosaico](cover.png)

A community build of [Mosaico Pocket](https://github.com/esp-mosaico/mosaico-idea-pocket) 1.3.2 that adds a **Muse AI** app. You talk to your own Muse from the board over Wi-Fi, and it answers aloud with captions on screen. After a one-time setup in the Muse phone app, you don't need the phone for normal use.

This is an unofficial project. It is not made, endorsed or supported by Meta or by the Mosaico Pocket authors.

## Before you install

- **You need your own Muse account and your own SDK token.** The firmware contains no token, and Muse AI cannot pair without one. Create it at [gadgets.muse.ai/settings/sdk-tokens](https://gadgets.muse.ai/settings/sdk-tokens) and read the [token terms](https://gadgets.muse.ai/sdk-terms): personal, non-commercial use, and do not share your token.
- **XiaoZhi voice is switched off in this build.** Muse AI uses the memory and microphone it needs. If you want XiaoZhi, install the original Mosaico Pocket.
- You need the Muse app on a phone, and Wi-Fi with internet access.
- The camera feature needs the camera module in the left slot.

## Set up

1. Install, then join Wi-Fi in the system settings.
2. Open **Muse AI**, tap the gear, then tap **Muse Cloud**.
3. Scan the QR code with a phone on the same Wi-Fi. Paste your SDK token and save.
4. In the Muse app, add the device named `MuseGadget-EMO1-…`. Confirm on the board when it asks.
5. Double-tap the screen and speak.

## Use

- **Talk:** double-tap the screen, tap the microphone button or press the AI button. Do the same to stop.
- **Voice note:** hold the AI button.
- **Photo:** swipe to the camera page, then snap to ask Muse about the picture.
- **Languages:** the screens are in English, Vietnamese or Chinese. Tap the language button to change.

You can also try saying "Hi Muse" to start. This is experimental.

## What happens to your data

- While a conversation is on, your voice goes to your own Muse account. So does a photo when you take one in Muse AI. The replies come back the same way.
- The board tells Muse its device name, model and status so that Muse can reach it.
- Your SDK token and Muse sign-in are stored on the board, unencrypted. Anyone with physical access to the board could read them. Unpair it in the Muse app before you give it away.
- The token page works over your local Wi-Fi without encryption, and only while its QR code is on screen. Use a network you trust.
- The author of this build receives nothing.

## Known limits

- If the board has been off or offline for a long time, it may show **ASLEEP**. Open the Muse app on the phone once to wake Muse.
- Muse and its SDK tokens can change or stop working at any time.

Source code: [trinhhaox/mosaico-idea-pocket, branch feat/muse-ai](https://github.com/trinhhaox/mosaico-idea-pocket/tree/feat/muse-ai) (Apache-2.0)

---

# Pocket + Muse AI (tiếng Việt)

Bản cộng đồng của Mosaico Pocket 1.3.2, có thêm ứng dụng **Muse AI**. Bạn nói chuyện với Muse của mình ngay trên mạch qua Wi-Fi, Muse trả lời bằng giọng nói kèm phụ đề. Chỉ cần thiết lập một lần bằng app Muse; sau đó dùng bình thường không cần điện thoại.

Đây là dự án không chính thức, không do Meta hay nhóm Mosaico Pocket làm, bảo trợ hoặc hỗ trợ.

## Trước khi cài

- **Bạn cần tài khoản Muse và SDK token của riêng mình.** Firmware không chứa token, và không có token thì không ghép đôi được. Tạo tại [gadgets.muse.ai/settings/sdk-tokens](https://gadgets.muse.ai/settings/sdk-tokens) và đọc [điều khoản](https://gadgets.muse.ai/sdk-terms): chỉ dùng cá nhân, phi thương mại, không chia sẻ token.
- **Bản này tắt giọng nói XiaoZhi** để dành bộ nhớ và micro cho Muse AI. Nếu muốn dùng XiaoZhi, hãy cài Mosaico Pocket gốc.
- Cần app Muse trên điện thoại và Wi-Fi có internet.
- Muốn chụp ảnh thì cần mô-đun camera ở khe trái.

## Thiết lập

1. Cài firmware, rồi kết nối Wi-Fi trong cài đặt hệ thống.
2. Mở **Muse AI**, chạm bánh răng, rồi chạm **Máy chủ Muse**.
3. Quét mã QR bằng điện thoại cùng mạng Wi-Fi, dán SDK token và lưu.
4. Trong app Muse, thêm thiết bị tên `MuseGadget-EMO1-…`. Xác nhận trên mạch khi được hỏi.
5. Chạm đúp màn hình rồi nói.

## Dữ liệu của bạn

- Khi đang trò chuyện, giọng nói của bạn được gửi tới tài khoản Muse của chính bạn. Ảnh chụp trong Muse AI cũng vậy.
- SDK token và phiên đăng nhập Muse lưu trên mạch, không mã hoá. Hãy huỷ ghép đôi trong app Muse trước khi đưa mạch cho người khác.
- Trang nhập token chạy trong Wi-Fi nội bộ, không mã hoá, và chỉ mở khi mã QR đang hiện. Hãy dùng mạng bạn tin tưởng.
- Người làm bản này không nhận dữ liệu nào.

Nếu mạch tắt hoặc mất mạng lâu và báo **MUSE ĐANG NGỦ**, hãy mở app Muse trên điện thoại một lần.
