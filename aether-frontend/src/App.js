import React, { useEffect, useState } from 'react';

function App() {
  const [ws, setWs] = useState(null);
  const [messages, setMessages] = useState([]);

  useEffect(() => {
    const socket = new WebSocket('ws://localhost:6789');
    socket.onopen = () => {
      console.log("Connected to the signaling server.");
    };
    socket.onmessage = (event) => {
      const message = JSON.parse(event.data);
      console.log("Received message:", message);
      setMessages(prev => [...prev, message]);
    };
    setWs(socket);
    return () => socket.close();
  }, []);

  const sendResourceRequest = () => {
    if(ws && ws.readyState === WebSocket.OPEN) {
      const message = {
        type: "resource_request",
        from: "peer1", // In production, use dynamic IDs
        to: "peer2",   // Specify the target peer
        resources: {
          cpu: "2 cores",
          gpu: "NVIDIA GTX 1080",
          memory: "4GB",
          storage: "10GB"
        }
      };
      ws.send(JSON.stringify(message));
    }
  };

  return (
    <div>
      <h1>Aether P2P Gaming Platform</h1>
      <button onClick={sendResourceRequest}>Send Resource Request</button>
      <div>
        <h2>Incoming Messages:</h2>
        <ul>
          {messages.map((msg, index) => (
            <li key={index}>{JSON.stringify(msg)}</li>
          ))}
        </ul>
      </div>
    </div>
  );
}

export default App;
